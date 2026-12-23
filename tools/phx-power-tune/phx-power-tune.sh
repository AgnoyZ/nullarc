#!/bin/bash
# Standalone boot-time power tuning for nullarc on Phoenix / Hawk Point (Radeon 780M):
# #14 PhxBringup SMU power management (debug.phx_pm_*) and #21 PhxCPPC (debug.phx_cppc_*).
# Writes sysctls only: never modifies EFI, kexts, SIP or phxboot.
# Kill switch: touch /Users/Shared/gpu/phxpm-off
# Config file: /Library/Preferences/local.nullarc.phx-power-tune.conf
# PHX_TUNE_DRY_RUN=1 logs the writes without making them; PHX_TUNE_* override the paths (tests).
#
# GPU PM is gated on the v2 startup when the package installed its gate file
# (/Users/Shared/phx-v2/startup/pm-gate.conf, naming the startup tool and its config): this boot's startup
# must be ready (--boot-state 0) AND --pm-ready must pass (build 36: the v2 contract, both queues and a
# valid DPM range; build 34: the legacy DPM rule). state==1 alone is never enough. Only a gate file that is
# definitely ABSENT keeps the legacy state==1 gate of the original build-34 installation; a gate path that
# exists but is unusable (bad format, missing/relative references, unreadable, not a regular file, dangling
# symlink) skips GPU PM instead of falling back. CPPC stays independent in every case.
set -u

CONF="${PHX_TUNE_CONF:-/Library/Preferences/local.nullarc.phx-power-tune.conf}"
KILL_SWITCH="${PHX_TUNE_OFF:-/Users/Shared/gpu/phxpm-off}"
PHXBOOT_MARK="${PHX_TUNE_MARK:-/var/db/phxboot.pending}"
LOG="${PHX_TUNE_LOG:-/var/log/phx-power-tune.log}"
WAIT_MAX_S="${PHX_TUNE_WAIT_MAX:-180}"
GUARD_S="${PHX_TUNE_GUARD_S:-2}"
DRY_RUN="${PHX_TUNE_DRY_RUN:-0}"
V2_GATE="${PHX_TUNE_V2_GATE:-/Users/Shared/phx-v2/startup/pm-gate.conf}"
V2_PYTHON="${PHX_TUNE_V2_PYTHON:-/usr/bin/python3}"
V2_TOOL=""
V2_CONFIG=""
# legacy: no gate path at all; v2: a valid gate file; refuse: a gate path exists but is unusable
V2_MODE="legacy"

# Defaults (empirically verified on Ryzen 8845HS / H 255 + Radeon 780M)
PM_CG=1
PM_MODE=1
PM_GFX_MAX=0
CPPC_ENABLE=1
CPPC_BOOST=1
CPPC_MIN=-2
CPPC_MAX=-2
CPPC_EPP=128
# Opt-in boot-persistent SDMA0 unhalt + GFXOFF (Stage 2; strict default 0 = no behavior change)
PHX_SDMA_UNHALT=0
PHX_GFXOFF=0
SDMA_OFF="${PHX_TUNE_SDMA_OFF:-/Users/Shared/gpu/phxsdma-off}"
GFXOFF_OFF="${PHX_TUNE_GFXOFF_OFF:-/Users/Shared/gpu/phxgfxoff-off}"
GFXOFF_PENDING="${PHX_TUNE_GFXOFF_PENDING:-/var/db/phxgfxoff.pending}"
GFXOFF_SETTLE_S="${PHX_TUNE_GFXOFF_SETTLE_S:-60}"
PHXCTL_BIN="${PHX_TUNE_PHXCTL:-/Users/Shared/phx-v2/gpu/phxctl/phxctl}"
UNSAFE_EPP="${PHX_TUNE_UNSAFE_EPP:-0}"
# Item 245/248: opt-in GFX floor + resident PMF/EC guard (default conservative; disable with PMF_WATCH=0)
PM_GFX_MIN=0
PMF_WATCH=1
PMF_POLL_S=3
PMF_STAPM_FLOOR_W=35
PMF_THERM_CEIL_C=78
PMF_AC_LIMIT_MW=45000
PMF_BATT_LIMIT_MW=25000
CPPC_BATT_MAX=135
PMF_BACKOFF_CPPC_MAX=130
PMF_HEAL_COOLDOWN_S=30
PMF_BACKOFF_S=60
PMF_WRITE_GAP_S=2
PMF_RECOVER_W=40
PMF_BACKOFF_W=25
PMF_ANOMALY_STREAK=2
# Item 267: the resident watch is a READ-ONLY diagnostic logger by default (PMF_WATCH_WRITE=0).
# PMF_WATCH_WRITE=1 (alias PMF_WATCH_HEAL=1) is an explicit opt-in that restores the legacy watch
# heal writes (DYTC reassert / ALIB(0x0C) / CPPC backoff). Boot-time tuning is never affected.
PMF_WATCH_WRITE=0
PMF_LOAD_MIN_MW=25000
# Item 267: opt-in one-shot boot DYTC mode (default keep = no extra write). Applied once in the
# boot apply path after the v2 gate/fault checks; never written inside the --watch loop.
DYTC_BOOT_MODE=""
WATCH=0

for arg in "$@"; do
    case "$arg" in
        --dry-run) DRY_RUN=1 ;;
        --unsafe-epp) UNSAFE_EPP=1 ;;
        --watch) WATCH=1 ;;
        -h|--help)
            echo "Usage: phx-power-tune.sh [--dry-run] [--unsafe-epp] [--watch]"
            echo "Environment: PHX_TUNE_DRY_RUN=1 PHX_TUNE_CONF=... (see conf keys)"
            exit 0 ;;
        *) echo "WARN: ignoring unknown argument: $arg" >&2 ;;
    esac
done

log() {
    local ts
    ts="$(date '+%F %T')"
    printf '%s [phx-power-tune] %s\n' "$ts" "$*" >>"$LOG" 2>/dev/null || true
    printf '%s [phx-power-tune] %s\n' "$ts" "$*"
}

is_int() {
    case "$1" in
        ''|'-') return 1 ;;
        -* ) case "${1#-}" in *[!0-9]*) return 1 ;; esac ;;
        *  ) case "$1" in *[!0-9]*) return 1 ;; esac ;;
    esac
    return 0
}

in_range() {
    is_int "$1" && [ "$1" -ge "$2" ] && [ "$1" -le "$3" ]
}

load_conf() {
    [ -f "$CONF" ] || return 0
    local line key val
    while IFS= read -r line || [ -n "$line" ]; do
        line="${line%%#*}"
        line="$(printf '%s' "$line" | tr -d ' \t\r')"
        [ -n "$line" ] || continue
        key="${line%%=*}"
        val="${line#*=}"
        [ "$key" != "$line" ] || continue
        # Item 267: DYTC_BOOT_MODE is a string key (keep/duap/dupf/dubt or 0/1/2/3). Invalid values
        # warn and fall back to keep (fail-closed, the daemon never exits non-zero for a bad value).
        if [ "$key" = "DYTC_BOOT_MODE" ]; then
            case "$val" in
                ''|keep|off|0) DYTC_BOOT_MODE="" ;;
                duap|1) DYTC_BOOT_MODE="duap" ;;
                dupf|2) DYTC_BOOT_MODE="dupf" ;;
                dubt|3) DYTC_BOOT_MODE="dubt" ;;
                *) log "WARN: ignoring invalid DYTC_BOOT_MODE=$val in $CONF"; DYTC_BOOT_MODE="" ;;
            esac
            continue
        fi
        if ! is_int "$val"; then
            log "WARN: ignoring non-integer $key=$val in $CONF"
            continue
        fi
        case "$key" in
            PM_CG)       in_range "$val" 0 1     && PM_CG="$val"       || log "WARN: PM_CG out of range: $val" ;;
            PM_MODE)     in_range "$val" 0 2     && PM_MODE="$val"     || log "WARN: PM_MODE out of range: $val" ;;
            PM_GFX_MAX)  in_range "$val" 0 4000  && PM_GFX_MAX="$val"  || log "WARN: PM_GFX_MAX out of range: $val" ;;
            PM_GFX_MIN)  in_range "$val" 0 4000  && PM_GFX_MIN="$val"  || log "WARN: PM_GFX_MIN out of range: $val" ;;
            PMF_WATCH)   in_range "$val" 0 1     && PMF_WATCH="$val"   || log "WARN: PMF_WATCH out of range: $val" ;;
            PMF_POLL_S)  in_range "$val" 1 60    && PMF_POLL_S="$val"  || log "WARN: PMF_POLL_S out of range: $val" ;;
            PMF_STAPM_FLOOR_W) in_range "$val" 10 50 && PMF_STAPM_FLOOR_W="$val" || log "WARN: PMF_STAPM_FLOOR_W out of range: $val" ;;
            PMF_THERM_CEIL_C)  in_range "$val" 50 95 && PMF_THERM_CEIL_C="$val"  || log "WARN: PMF_THERM_CEIL_C out of range: $val" ;;
            PMF_AC_LIMIT_MW)   in_range "$val" 15000 50000 && PMF_AC_LIMIT_MW="$val" || log "WARN: PMF_AC_LIMIT_MW out of range: $val" ;;
            PMF_BATT_LIMIT_MW) in_range "$val" 15000 50000 && PMF_BATT_LIMIT_MW="$val" || log "WARN: PMF_BATT_LIMIT_MW out of range: $val" ;;
            CPPC_BATT_MAX)     in_range "$val" 0 255 && CPPC_BATT_MAX="$val" || log "WARN: CPPC_BATT_MAX out of range: $val" ;;
            # Item 267: watch writes are opt-in. PMF_WATCH_WRITE=0 (default) keeps the watch a
            # read-only diagnostic logger; 1 (alias PMF_WATCH_HEAL=1) enables the heal writes.
            PMF_WATCH_WRITE)       in_range "$val" 0 1 && PMF_WATCH_WRITE="$val" || log "WARN: PMF_WATCH_WRITE out of range: $val" ;;
            PMF_WATCH_HEAL)        in_range "$val" 0 1 && PMF_WATCH_WRITE="$val" || log "WARN: PMF_WATCH_HEAL out of range: $val" ;;
            PMF_LOAD_MIN_MW)       in_range "$val" 0 60000 && PMF_LOAD_MIN_MW="$val" || log "WARN: PMF_LOAD_MIN_MW out of range: $val" ;;
            PMF_ANOMALY_STREAK)    in_range "$val" 1 10 && PMF_ANOMALY_STREAK="$val" || log "WARN: PMF_ANOMALY_STREAK out of range: $val" ;;
            PMF_HEAL_COOLDOWN_S)   in_range "$val" 1 600 && PMF_HEAL_COOLDOWN_S="$val" || log "WARN: PMF_HEAL_COOLDOWN_S out of range: $val" ;;
            PMF_BACKOFF_CPPC_MAX)  in_range "$val" 0 255 && PMF_BACKOFF_CPPC_MAX="$val" || log "WARN: PMF_BACKOFF_CPPC_MAX out of range: $val" ;;
            # Legacy Item 245 keys: accepted silently so an existing config keeps parsing cleanly.
            # PMF_CONFIRM_SAMPLES maps to PMF_ANOMALY_STREAK; PMF_HEAL_INTERVAL_S only raises the
            # cooldown (the old 10 s default must not defeat the new load-gated cooldown floor).
            PMF_CONFIRM_SAMPLES)   in_range "$val" 1 10 && PMF_ANOMALY_STREAK="$val" || log "WARN: PMF_CONFIRM_SAMPLES out of range: $val" ;;
            PMF_FALLBACK_CPPC_MAX) in_range "$val" 0 255 && PMF_BACKOFF_CPPC_MAX="$val" || log "WARN: PMF_FALLBACK_CPPC_MAX out of range: $val" ;;
            PMF_HEAL_INTERVAL_S)
                if in_range "$val" 1 600; then
                    [ "$val" -gt "$PMF_HEAL_COOLDOWN_S" ] && PMF_HEAL_COOLDOWN_S="$val"
                else
                    log "WARN: PMF_HEAL_INTERVAL_S out of range: $val"
                fi ;;
            PMF_BACKOFF_S)         in_range "$val" 5 600 && PMF_BACKOFF_S="$val" || log "WARN: PMF_BACKOFF_S out of range: $val" ;;
            PMF_WRITE_GAP_S)       in_range "$val" 0 10 && PMF_WRITE_GAP_S="$val" || log "WARN: PMF_WRITE_GAP_S out of range: $val" ;;
            PMF_RECOVER_W)         in_range "$val" 20 50 && PMF_RECOVER_W="$val" || log "WARN: PMF_RECOVER_W out of range: $val" ;;
            PMF_BACKOFF_W)         in_range "$val" 10 35 && PMF_BACKOFF_W="$val" || log "WARN: PMF_BACKOFF_W out of range: $val" ;;
            CPPC_ENABLE) in_range "$val" 0 1     && CPPC_ENABLE="$val" || log "WARN: CPPC_ENABLE out of range: $val" ;;
            CPPC_BOOST)  in_range "$val" 0 1     && CPPC_BOOST="$val"  || log "WARN: CPPC_BOOST out of range: $val" ;;
            CPPC_MIN)    in_range "$val" -2 255  && CPPC_MIN="$val"    || log "WARN: CPPC_MIN out of range: $val" ;;
            CPPC_MAX)    in_range "$val" -2 255  && CPPC_MAX="$val"    || log "WARN: CPPC_MAX out of range: $val" ;;
            CPPC_EPP)
                if in_range "$val" -1 255; then
                    if [ "$val" -lt 96 ] && [ "$UNSAFE_EPP" != "1" ]; then
                        log "ERROR: refusing CPPC_EPP=$val (<96 trips debug.phx_pm_throttler=1 and clamps CPU; keeping 128; use --unsafe-epp to override)"
                        CPPC_EPP=128
                    else
                        CPPC_EPP="$val"
                    fi
                else
                    log "WARN: CPPC_EPP out of range: $val"
                fi ;;
            PHX_SDMA_UNHALT) in_range "$val" 0 1 && PHX_SDMA_UNHALT="$val" || log "WARN: PHX_SDMA_UNHALT out of range: $val" ;;
            PHX_GFXOFF|PM_GFXOFF) in_range "$val" 0 1 && PHX_GFXOFF="$val" || log "WARN: $key out of range: $val" ;;
            *)           log "WARN: unknown config key $key" ;;
        esac
    done <"$CONF"
}

sget() {
    sysctl -n "$1" 2>/dev/null || echo ""
}

sset() {
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY_RUN: sysctl -w $1=$2"
        return 0
    fi
    sysctl -w "$1=$2" >/dev/null 2>&1
}

# A gate path is present when anything occupies it, including a dangling symlink (`-e` is false there) or a
# non-regular file. Only a definitely absent path may use the legacy gate.
v2_gate_present() {
    [ -e "$V2_GATE" ] || [ -L "$V2_GATE" ]
}

# The v2 package installs this root-owned KEY=value file (never sourced) naming the startup tool and the
# config the PM daemon must gate on. A missing file keeps the original build-34 behavior; a file that names
# anything but two absolute, existing, whitespace-free paths is refused, never half-applied and never
# silently downgraded to the legacy gate.
load_v2_gate() {
    [ -f "$V2_GATE" ] && [ -r "$V2_GATE" ] && [ -x "$V2_PYTHON" ] || return 1
    local line key val tool="" config=""
    while IFS= read -r line || [ -n "$line" ]; do
        line="${line%%#*}"
        line="$(printf '%s' "$line" | tr -d ' \t\r')"
        [ -n "$line" ] || continue
        key="${line%%=*}"
        val="${line#*=}"
        [ "$key" != "$line" ] || return 1
        case "$key" in
            PHX_V2_GATE_TOOL)   tool="$val" ;;
            PHX_V2_GATE_CONFIG) config="$val" ;;
            *) return 1 ;;
        esac
    done <"$V2_GATE" || return 1
    [ -n "$tool" ] && [ -n "$config" ] || return 1
    case "$tool$config" in *[!A-Za-z0-9._/-]*) return 1 ;; esac
    case "$tool" in /*) ;; *) return 1 ;; esac
    case "$config" in /*) ;; *) return 1 ;; esac
    [ -x "$tool" ] && [ -f "$config" ] || return 1
    V2_TOOL="$tool"
    V2_CONFIG="$config"
    V2_MODE="v2"
    return 0
}

# The startup gate. `--boot-state` keys the once-per-boot journal to the RUNNING boot: 0 ready, 1 failed,
# 2 pending/running/other-boot, 3 boot unknown. Only 0 may proceed, and only if `--pm-ready` also passes.
# A failed startup refuses GPU PM immediately; pending/unknown states are retried for the wait budget and
# then refused. A kill switch that appears during the gate exits without writing anything.
v2_gate() {
    if [ "$V2_MODE" = "refuse" ]; then
        log "v2 gate: unusable gate path; GPU PM is skipped (CPPC remains independent)"
        return 1
    fi
    if [ "$V2_MODE" != "v2" ]; then
        log "v2 gate: no v2 startup gate configured; legacy state==1 gate"
        return 0
    fi
    local waited=0 rc=2 out
    while :; do
        if [ -e "$KILL_SWITCH" ]; then
            log "kill switch appeared during the v2 gate: exiting"
            exit 0
        fi
        out="$("$V2_PYTHON" -B "$V2_TOOL" --config "$V2_CONFIG" --boot-state 2>&1)"; rc=$?
        case "$rc" in
            0|1) break ;;
        esac
        [ "$waited" -ge "$WAIT_MAX_S" ] && break
        sleep 2
        waited=$((waited + 2))
    done
    if [ "$rc" -ne 0 ]; then
        log "v2 gate: this boot's startup is not ready (boot-state rc=$rc): $out; skipping GPU PM"
        return 1
    fi
    log "v2 gate: boot-state ready: $out"
    out="$("$V2_PYTHON" -B "$V2_TOOL" --config "$V2_CONFIG" --pm-ready 2>&1)"; rc=$?
    if [ "$rc" -ne 0 ]; then
        log "v2 gate: --pm-ready rc=$rc: $out; skipping GPU PM"
        return 1
    fi
    log "v2 gate: pm-ready: $out"
    return 0
}

# ---- Opt-in SDMA0 unhalt + GFXOFF (Stage 2; both config keys default 0) ----
# Guards, all fail-safe: v2 boot-state/pm-ready gate passed, all kill switches
# absent, all five Phx fault counters == 0, boot-loop marker written BEFORE any
# SDMA0/GFXOFF write and cleared ONLY after the healthy steady-state window,
# and CPPC_EPP kept >= 96 (128 default). Default 0 skips this block entirely.
GATE_OK=0
SDMA_UNHALT_APPLIED=0
GFXOFF_ARMED=0
F32_ORIG=""
CNTL_ORIG=""
CGCG_ORIG=""
ws_before=""

is_hex_reg() {
    case "$1" in
        0x[0-9a-fA-F]*) return 0 ;;
        0X[0-9a-fA-F]*) return 0 ;;
        *) return 1 ;;
    esac
}

optin_enabled() {
    [ "$PHX_SDMA_UNHALT" = "1" ] || [ "$PHX_GFXOFF" = "1" ]
}

plan_gfxoff_optin_dry_run() {
    optin_enabled || return 0
    log "DRY_RUN: opt-in requested PHX_SDMA_UNHALT=$PHX_SDMA_UNHALT PHX_GFXOFF=$PHX_GFXOFF"
    if [ -e "$SDMA_OFF" ] || [ -e "$GFXOFF_OFF" ]; then
        log "DRY_RUN: GFXOFF/SDMA opt-in skipped (kill switch present: $SDMA_OFF or $GFXOFF_OFF)"
        return 0
    fi
    if [ -e "$GFXOFF_PENDING" ]; then
        log "DRY_RUN: GFXOFF/SDMA opt-in refused (boot-loop marker exists: $GFXOFF_PENDING)"
        return 0
    fi
    log "DRY_RUN: would write $GFXOFF_PENDING before any SDMA0/GFXOFF write"
    if [ "$PHX_SDMA_UNHALT" = "1" ]; then
        log "DRY_RUN: phxctl wreg 0xF89A clear bit0; 0x127C set bit28; 0x12BC set bit1 (readback verified)"
    fi
    if [ "$PHX_GFXOFF" = "1" ]; then
        log "DRY_RUN: sysctl -w debug.phx_gfxoff_ms=500; sysctl -w debug.phx_gfxoff=1; wait ${GFXOFF_SETTLE_S}s healthy; clear $GFXOFF_PENDING"
    fi
    return 0
}

phxctl_reg_read() {
    local reg="$1" out line val
    [ -x "$PHXCTL_BIN" ] || return 1
    out="$("$PHXCTL_BIN" regs "$reg" 2>/dev/null)" || return 1
    line="$(printf '%s\n' "$out" | grep -i "0x0*${reg#0x}" | head -n1)"
    [ -n "$line" ] || line="$out"
    val="$(printf '%s\n' "$line" | sed -n 's/.*: *\(0x[0-9a-fA-F][0-9a-fA-F]*\).*/\1/p' | head -n1)"
    [ -n "$val" ] || return 1
    printf '%s\n' "$val"
}

phxctl_reg_write() {
    local reg="$1" val="$2" out
    [ -x "$PHXCTL_BIN" ] || return 1
    out="$("$PHXCTL_BIN" wreg "$reg" "$val" 2>&1)" || return 1
    case "$out" in
        *"kr 0x00000000"*) return 0 ;;
        *) return 1 ;;
    esac
}

gf_faults_zero() {
    local c v
    for c in debug.phx_pm_errors debug.phx_hang_kills debug.phx_soft_resets debug.phx_uma_vram_faults debug.phxfb_zc_faults; do
        v="$(sget "$c")"; v="${v:-0}"
        if [ "$v" != "0" ]; then
            log "GFXOFF/SDMA guard: fault counter $c=$v (must be 0)"
            return 1
        fi
    done
    return 0
}

gf_health_check() {
    local ws_now c v
    if [ -e "$SDMA_OFF" ] || [ -e "$GFXOFF_OFF" ]; then
        log "GFXOFF/SDMA health: kill switch appeared ($SDMA_OFF / $GFXOFF_OFF)"
        return 1
    fi
    ws_now="$(pgrep -x WindowServer | head -n1 || echo 0)"
    if [ "$ws_now" != "$ws_before" ]; then
        log "GFXOFF/SDMA health: WindowServer PID changed $ws_before->$ws_now"
        return 1
    fi
    for c in debug.phx_pm_errors debug.phx_hang_kills debug.phx_soft_resets debug.phx_uma_vram_faults debug.phxfb_zc_faults; do
        v="$(sget "$c")"; v="${v:-0}"
        if [ "$v" != "0" ]; then
            log "GFXOFF/SDMA health: fault counter $c=$v"
            return 1
        fi
    done
    if [ "$PHX_GFXOFF" = "1" ]; then
        v="$(sget debug.phx_gfxoff_errors)"; v="${v:-0}"
        if [ "$v" != "0" ]; then
            log "GFXOFF/SDMA health: debug.phx_gfxoff_errors=$v"
            return 1
        fi
        v="$(sget debug.phx_gfxoff_reason)"; v="${v:-0}"
        if [ "$v" != "0" ]; then
            log "GFXOFF/SDMA health: debug.phx_gfxoff_reason=$v"
            return 1
        fi
        v="$(sget debug.phx_gfxoff_state)"
        if [ "$v" = "3" ]; then
            log "GFXOFF/SDMA health: debug.phx_gfxoff_state=3 (refused)"
            return 1
        fi
    fi
    return 0
}

restore_sdma_regs() {
    [ "$SDMA_UNHALT_APPLIED" = "1" ] || return 0
    if is_hex_reg "$F32_ORIG"; then
        phxctl_reg_write 0xF89A "$(printf '0x%08x' $(( (F32_ORIG | 1) & 0xFFFFFFFF )))" >/dev/null 2>&1 || true
    fi
    if is_hex_reg "$CNTL_ORIG"; then
        phxctl_reg_write 0x127C "$(printf '0x%08x' $(( CNTL_ORIG & 0xFFFFFFFF )))" >/dev/null 2>&1 || true
    fi
    if is_hex_reg "$CGCG_ORIG"; then
        phxctl_reg_write 0x12BC "$(printf '0x%08x' $(( CGCG_ORIG & 0xFFFFFFFF )))" >/dev/null 2>&1 || true
    fi
    SDMA_UNHALT_APPLIED=0
    log "GFXOFF/SDMA cleanup: restored SDMA0 registers (halt/ctrl/cgcg)"
}

run_gfxoff_optin() {
    optin_enabled || return 0
    log "GFXOFF/SDMA opt-in requested (PHX_SDMA_UNHALT=$PHX_SDMA_UNHALT PHX_GFXOFF=$PHX_GFXOFF)"
    if [ -e "$SDMA_OFF" ] || [ -e "$GFXOFF_OFF" ]; then
        log "GFXOFF/SDMA skipped: kill switch present ($SDMA_OFF or $GFXOFF_OFF)"
        return 0
    fi
    if [ "$GATE_OK" != "1" ]; then
        log "GFXOFF/SDMA skipped: v2 boot-state/pm-ready gate did not pass"
        return 0
    fi
    if ! gf_faults_zero; then
        log "GFXOFF/SDMA skipped: pre-existing Phx fault counter is non-zero"
        return 0
    fi
    if [ -e "$GFXOFF_PENDING" ]; then
        log "GFXOFF/SDMA REFUSED: boot-loop marker $GFXOFF_PENDING exists from a previous boot; inspect before removing"
        return 0
    fi
    if [ "$CPPC_EPP" -lt 96 ] && [ "$UNSAFE_EPP" != "1" ]; then
        log "GFXOFF/SDMA skipped: CPPC_EPP=$CPPC_EPP violates safe minimum 96"
        return 0
    fi
    # Prefer the in-kernel Wave 3 sysctl path (debug.phx_gfxoff_sdma_unhalt / debug.phx_gfxoff_sdma_ok)
    # when phxdebug=1 is absent or phxctl is unavailable; fall back to phxctl debug registers when available.
    local kernel_unhalt_sup="0"
    if [ -n "$(sget debug.phx_gfxoff_sdma_unhalt)" ]; then
        kernel_unhalt_sup="1"
    fi
    if [ "$kernel_unhalt_sup" != "1" ] && [ ! -x "$PHXCTL_BIN" ]; then
        log "GFXOFF/SDMA skipped: neither debug.phx_gfxoff_sdma_unhalt nor PHXCTL_BIN=$PHXCTL_BIN available; cannot verify SDMA0 state"
        return 0
    fi
    if ! (umask 022; printf 'pid=%s started=%s\n' "$$" "$(date +%s)" > "$GFXOFF_PENDING") 2>/dev/null; then
        log "GFXOFF/SDMA skipped: cannot create boot-loop marker $GFXOFF_PENDING"
        return 0
    fi
    log "GFXOFF/SDMA: wrote boot-loop marker $GFXOFF_PENDING"
    ws_before="$(pgrep -x WindowServer | head -n1 || echo 0)"
    SDMA_UNHALT_APPLIED=0
    GFXOFF_ARMED=0
    if [ "$kernel_unhalt_sup" = "1" ] && [ ! -x "$PHXCTL_BIN" ]; then
        if [ "$PHX_SDMA_UNHALT" = "1" ]; then
            if ! sset debug.phx_gfxoff_sdma_unhalt 1; then
                log "ERROR: failed setting debug.phx_gfxoff_sdma_unhalt=1 (marker left at $GFXOFF_PENDING)"
                return 1
            fi
            local kwait=0 ksdma=""
            while [ "$kwait" -lt 5 ]; do
                ksdma="$(sget debug.phx_gfxoff_sdma_ok)"
                [ "$ksdma" = "1" ] && break
                sleep 1
                kwait=$((kwait + 1))
            done
            if [ "$ksdma" != "1" ]; then
                log "ERROR: in-kernel SDMA0 unhalt did not verify (debug.phx_gfxoff_sdma_ok=${ksdma:-missing}; marker left at $GFXOFF_PENDING)"
                sset debug.phx_gfxoff_sdma_unhalt 0 || true
                return 1
            fi
            log "SDMA0 unhalt OK (in-kernel): sdma_ok=$ksdma f32=$(sget debug.phx_gfxoff_sdma_f32) cntl=$(sget debug.phx_gfxoff_sdma_cntl) cgcg=$(sget debug.phx_gfxoff_sdma_cgcg)"
        else
            if [ "$(sget debug.phx_gfxoff_sdma_ok)" != "1" ]; then
                log "ERROR: SDMA0 not verified unhalted (debug.phx_gfxoff_sdma_ok=$(sget debug.phx_gfxoff_sdma_ok)); enable PHX_SDMA_UNHALT=1 or boot with --sdma (marker left at $GFXOFF_PENDING)"
                return 1
            fi
        fi
    else
        if ! F32_ORIG="$(phxctl_reg_read 0xF89A)" || ! is_hex_reg "$F32_ORIG"; then
            log "ERROR: GFXOFF/SDMA failed reading SDMA0_F32_CNTL; aborting (marker left)"
            return 1
        fi
        if ! CNTL_ORIG="$(phxctl_reg_read 0x127C)" || ! is_hex_reg "$CNTL_ORIG"; then
            log "ERROR: GFXOFF/SDMA failed reading SDMA0_CNTL; aborting (marker left)"
            return 1
        fi
        if ! CGCG_ORIG="$(phxctl_reg_read 0x12BC)" || ! is_hex_reg "$CGCG_ORIG"; then
            log "ERROR: GFXOFF/SDMA failed reading SDMA0_RLC_CGCG_CTRL; aborting (marker left)"
            return 1
        fi

        if [ "$PHX_SDMA_UNHALT" = "1" ]; then
            f32_new=$(( (F32_ORIG & ~1) & 0xFFFFFFFF ))
            cntl_new=$(( (CNTL_ORIG | 0x10000000) & 0xFFFFFFFF ))
            cgcg_new=$(( (CGCG_ORIG | 0x2) & 0xFFFFFFFF ))
            if ! phxctl_reg_write 0xF89A "$(printf '0x%08x' "$f32_new")"; then
                log "ERROR: SDMA0 unhalt write F32_CNTL failed (marker left at $GFXOFF_PENDING)"
                return 1
            fi
            SDMA_UNHALT_APPLIED=1
            if ! phxctl_reg_write 0x127C "$(printf '0x%08x' "$cntl_new")"; then
                log "ERROR: SDMA0 unhalt write CNTL failed (marker left at $GFXOFF_PENDING)"
                restore_sdma_regs
                return 1
            fi
            if ! phxctl_reg_write 0x12BC "$(printf '0x%08x' "$cgcg_new")"; then
                log "ERROR: SDMA0 unhalt write RLC_CGCG_CTRL failed (marker left at $GFXOFF_PENDING)"
                restore_sdma_regs
                return 1
            fi
            rb_f32="$(phxctl_reg_read 0xF89A || true)"
            rb_cntl="$(phxctl_reg_read 0x127C || true)"
            rb_cgcg="$(phxctl_reg_read 0x12BC || true)"
            if ! is_hex_reg "$rb_f32" || ! is_hex_reg "$rb_cntl" || ! is_hex_reg "$rb_cgcg" || \
               [ $(( rb_f32 & 1 )) -ne 0 ] || [ $(( rb_cntl & 0x10000000 )) -eq 0 ] || [ $(( rb_cgcg & 2 )) -eq 0 ]; then
                log "ERROR: SDMA0 unhalt readback verification failed (F32=$rb_f32 CNTL=$rb_cntl CGCG=$rb_cgcg; marker left at $GFXOFF_PENDING)"
                restore_sdma_regs
                return 1
            fi
            log "SDMA0 unhalt OK: F32=$rb_f32 CNTL=$rb_cntl CGCG=$rb_cgcg"
        else
            if [ $(( F32_ORIG & 1 )) -ne 0 ] || [ $(( CNTL_ORIG & 0x10000000 )) -eq 0 ] || [ $(( CGCG_ORIG & 2 )) -eq 0 ]; then
                log "ERROR: SDMA0 halted/CGCG not ready (F32=$F32_ORIG CNTL=$CNTL_ORIG CGCG=$CGCG_ORIG); enable PHX_SDMA_UNHALT=1 or unhalt at boot (marker left at $GFXOFF_PENDING)"
                return 1
            fi
        fi
    fi

    if [ "$PHX_GFXOFF" = "1" ]; then
        if ! sset debug.phx_gfxoff_ms 500; then
            log "ERROR: failed setting debug.phx_gfxoff_ms=500 (marker left at $GFXOFF_PENDING)"
            restore_sdma_regs
            return 1
        fi
        if ! sset debug.phx_gfxoff 1; then
            log "ERROR: failed setting debug.phx_gfxoff=1 (marker left at $GFXOFF_PENDING)"
            sset debug.phx_gfxoff 0 || true
            restore_sdma_regs
            return 1
        fi
        GFXOFF_ARMED=1
    fi

    healthy=1
    gf_health_check || healthy=0
    remaining="$GFXOFF_SETTLE_S"
    while [ "$healthy" = "1" ] && [ "$remaining" -gt 0 ]; do
        step=5
        [ "$remaining" -lt "$step" ] && step="$remaining"
        sleep "$step"
        remaining=$((remaining - step))
        gf_health_check || healthy=0
    done
    if [ "$healthy" != "1" ]; then
        log "ERROR: GFXOFF/SDMA steady-state guard failed; disabling debug.phx_gfxoff and restoring SDMA0; marker left at $GFXOFF_PENDING"
        if [ "$GFXOFF_ARMED" = "1" ]; then
            sset debug.phx_gfxoff 0 || true
        fi
        restore_sdma_regs
        return 1
    fi
    rm -f "$GFXOFF_PENDING" 2>/dev/null || true
    log "GFXOFF/SDMA stable for ${GFXOFF_SETTLE_S}s: ws=$ws_before gfxoff_state=$(sget debug.phx_gfxoff_state) entries=$(sget debug.phx_gfxoff_entries) wakes=$(sget debug.phx_gfxoff_wakes) errors=$(sget debug.phx_gfxoff_errors); cleared $GFXOFF_PENDING"
    return 0
}

# ---- Item 267: opt-in one-shot boot DYTC mode (DYTC_BOOT_MODE; default keep) ----
# Maps the configured mode to the kernel whitelist value: 1 DUAP, 2 DUPF, 3 DUBT. Keep/off/0/unset
# return non-zero (no write). This runs once in the boot apply path only, never inside --watch.
dytc_boot_reassert_word() {
    case "${1:-}" in
        duap|1) printf '1\n' ;;
        dupf|2) printf '2\n' ;;
        dubt|3) printf '3\n' ;;
        *) return 1 ;;
    esac
}

dytc_boot_faults_zero() {
    local c v
    for c in debug.phx_pm_errors debug.phx_hang_kills debug.phx_soft_resets debug.phx_uma_vram_faults debug.phxfb_zc_faults; do
        v="$(sget "$c")"; v="${v:-0}"
        if [ "$v" != "0" ]; then
            log "DYTC boot mode guard: fault counter $c=$v (must be 0)"
            return 1
        fi
    done
    return 0
}

apply_dytc_boot_mode() {
    local val label sup disarmed status modev
    if ! val="$(dytc_boot_reassert_word "$DYTC_BOOT_MODE")"; then
        case "$DYTC_BOOT_MODE" in
            ''|keep|off|0) return 0 ;;
        esac
        log "WARN: DYTC_BOOT_MODE=$DYTC_BOOT_MODE is not supported; skipping"
        return 0
    fi
    case "$val" in
        1) label="DUAP" ;;
        2) label="DUPF" ;;
        3) label="DUBT" ;;
    esac
    if [ -e "$KILL_SWITCH" ]; then
        log "DYTC boot mode $label skipped: kill switch present ($KILL_SWITCH)"
        return 0
    fi
    if [ "$GATE_OK" != "1" ]; then
        log "DYTC boot mode $label skipped: v2 boot-state/pm-ready gate did not pass"
        return 0
    fi
    if ! dytc_boot_faults_zero; then
        log "DYTC boot mode $label skipped: pre-existing Phx fault counter is non-zero"
        return 0
    fi
    sup="$(sget debug.phx_pmf_supported)"
    if [ "$sup" != "1" ]; then
        log "DYTC boot mode $label skipped: debug.phx_pmf_supported=${sup:-missing} (must be 1)"
        return 0
    fi
    disarmed="$(sget debug.phx_pmf_disarmed)"
    if [ "$disarmed" != "0" ]; then
        log "DYTC boot mode $label skipped: debug.phx_pmf_disarmed=${disarmed:-missing} (must be 0)"
        return 0
    fi
    if ! sset debug.phx_pmf_dytc_reassert "$val"; then
        log "WARN: DYTC boot mode $label: debug.phx_pmf_dytc_reassert=$val failed"
        return 0
    fi
    # Single post-apply log read only; the --watch loop never reads debug.phx_pmf_dytc_status.
    status="$(sget debug.phx_pmf_dytc_status)"
    modev="$(sget debug.phx_pmf_dytc_mode)"
    log "DYTC boot mode $label applied: debug.phx_pmf_dytc_reassert=$val dytc_status=${status:-missing} dytc_mode=${modev:-missing} pmf_errors=$(sget debug.phx_pmf_errors) disarmed=$(sget debug.phx_pmf_disarmed)"
    return 0
}

# ---- Item 245/248/267: resident PMF/EC guard (--watch; PMF_WATCH=1) ----
# Low-overhead poll of fast sysctls only (never debug.phx_pmf_dytc_status: the kext caches that;
# a stale read triggers a 0.3-3.6 s live ACPI DYTC(2) evaluation).
# Item 267: the default is READ-ONLY diagnostics (PMF_WATCH_WRITE=0): the watch logs confirmed SPL
# cliff episodes and issues no sysctl writes at all. The legacy heal writes (DYTC DUAP reassert,
# ALIB(0x0C), CPPC max backoff, battery/AC profile) run only with the explicit opt-in
# PMF_WATCH_WRITE=1 (alias PMF_WATCH_HEAL=1). Boot-time PM_CG/PM_MODE/CPPC tuning is unaffected.
# Cliff criterion (Item 267 A/B): throttler bit 0 (SPL) is set AND stapm_cur < PMF_STAPM_FLOOR_W,
# REGARDLESS of socket_mw (the cliff itself clamps socket_mw to 3-6 W, far below the old
# 25000 mW gate, which is why every real cliff was ignored as "idle"). A throttler == 0 sample,
# even with low stapm_cur, is a smooth recovery ramp and is never classified as a cliff.
# Consecutive cliff samples are debounced by PMF_ANOMALY_STREAK and an episode is reported once.
# Write mode keeps the legacy cooldown/backoff/thermal-ceiling semantics; PMF_LOAD_MIN_MW is
# still parsed for config compatibility but no longer gates anomaly detection.
PMF_W_APPLIED_POWER=""
PMF_W_BAD_SAMPLES=0
PMF_W_HEAL_COUNT=0
PMF_W_BACKOFF=0
PMF_W_LAST_HEAL_TS=0
PMF_W_BACKOFF_TS=0
PMF_W_HOT_LOGGED=0
PMF_W_MISSING_LOGGED=0
PMF_W_CLIFF_ACTIVE=0
PMF_W_AC_CPPC_MAX=160

pmf_recover_backoff() {
    local reason="$1"
    log "watch: recovered ${reason}; restoring CPPC max ${PMF_W_AC_CPPC_MAX} and leaving backoff"
    pmf_set_cppc_max "$PMF_W_AC_CPPC_MAX" "backoff recovery"
    PMF_W_BACKOFF=0
    PMF_W_BACKOFF_TS=0
    PMF_W_HEAL_COUNT=0
    PMF_W_LAST_HEAL_TS=0
}

pmf_read_temp_mc() {
    local smc soc gfx best=""
    smc="$(sget debug.phx_smc_temp_mc)"
    soc="$(sget debug.phx_pm_soc_temp)"
    gfx="$(sget debug.phx_pm_gfx_temp)"
    if is_int "$smc" && [ "$smc" -gt 0 ]; then
        best="$smc"
    fi
    if is_int "$soc" && [ "$soc" -gt 0 ]; then
        local v=$((soc * 10))
        if [ -z "$best" ] || [ "$v" -gt "$best" ]; then best="$v"; fi
    fi
    if is_int "$gfx" && [ "$gfx" -gt 0 ]; then
        local v=$((gfx * 10))
        if [ -z "$best" ] || [ "$v" -gt "$best" ]; then best="$v"; fi
    fi
    printf '%s\n' "$best"
}

pmf_temp_state() {
    local mc
    mc="$(pmf_read_temp_mc)"
    if [ -z "$mc" ]; then
        printf 'unknown\n'
        return 0
    fi
    if [ "$mc" -ge $((PMF_THERM_CEIL_C * 1000)) ]; then
        printf 'hot:%s\n' "$mc"
    else
        printf 'ok:%s\n' "$mc"
    fi
}

pmf_power_source() {
    local out
    out="$(ioreg -r -c AppleSmartBattery 2>/dev/null || true)"
    if printf '%s\n' "$out" | grep -qE '"ExternalConnected"[[:space:]]*=[[:space:]]*Yes'; then
        printf 'ac\n'
        return 0
    fi
    if printf '%s\n' "$out" | grep -qE '"ExternalConnected"[[:space:]]*=[[:space:]]*No'; then
        printf 'batt\n'
        return 0
    fi
    out="$(pmset -g batt 2>/dev/null || true)"
    if printf '%s\n' "$out" | grep -q 'AC Power'; then
        printf 'ac\n'
        return 0
    fi
    if printf '%s\n' "$out" | grep -q 'Battery Power'; then
        printf 'batt\n'
        return 0
    fi
    printf 'batt\n'
}

pmf_ac_cppc_max() {
    if is_int "$CPPC_MAX" && [ "$CPPC_MAX" -ge 1 ] && [ "$CPPC_MAX" -le 255 ]; then
        printf '%s\n' "$CPPC_MAX"
    else
        printf '160\n'
    fi
}

pmf_set_cppc_max() {
    local target="$1" reason="$2"
    if [ "$CPPC_ENABLE" != "1" ]; then
        log "watch: CPPC_ENABLE=0; skipping cppc_max=$target ($reason)"
        return 0
    fi
    if [ "$(sget debug.phx_cppc_supported)" != "1" ]; then
        log "watch: PhxCPPC unsupported; skipping cppc_max=$target ($reason)"
        return 0
    fi
    if [ "$(sget debug.phx_cppc_max)" = "$target" ]; then
        return 0
    fi
    if sset debug.phx_cppc_max "$target"; then
        log "watch: debug.phx_cppc_max=$target ($reason)"
        return 0
    fi
    log "WARN: watch: failed setting debug.phx_cppc_max=$target ($reason)"
    return 1
}

pmf_apply_battery_profile() {
    local why="$1"
    log "watch: power=battery ($why): CPPC max ${CPPC_BATT_MAX}, ALIB ${PMF_BATT_LIMIT_MW}mW"
    pmf_set_cppc_max "$CPPC_BATT_MAX" "battery profile"
    if [ "$(sget debug.phx_pmf_supported)" = "1" ]; then
        if sset debug.phx_pmf_alib_mw "$PMF_BATT_LIMIT_MW"; then
            log "watch: PMF ALIB(0x0C) -> ${PMF_BATT_LIMIT_MW}mW (battery)"
        else
            log "WARN: watch: debug.phx_pmf_alib_mw=${PMF_BATT_LIMIT_MW} failed (battery)"
        fi
    else
        log "watch: PMF kernel sysctls unavailable; battery ALIB skipped (CPPC guard active)"
    fi
}

pmf_apply_ac_profile() {
    local why="$1"
    local ac_cppc
    ac_cppc="$(pmf_ac_cppc_max)"
    log "watch: power=AC ($why): CPPC max ${ac_cppc}, ALIB ${PMF_AC_LIMIT_MW}mW"
    pmf_set_cppc_max "$ac_cppc" "AC profile"
    if [ "$(sget debug.phx_pmf_supported)" = "1" ]; then
        if sset debug.phx_pmf_alib_mw "$PMF_AC_LIMIT_MW"; then
            log "watch: PMF ALIB(0x0C) -> ${PMF_AC_LIMIT_MW}mW (AC)"
        else
            log "WARN: watch: debug.phx_pmf_alib_mw=${PMF_AC_LIMIT_MW} failed (AC)"
        fi
    else
        log "watch: PMF kernel sysctls unavailable; AC ALIB skipped (CPPC guard active)"
    fi
}

pmf_heal_attempt() {
    local stapm="$1" throttler="$2" socket="$3" temp_state="$4" power="$5"
    local pmf_sup rc
    pmf_sup="$(sget debug.phx_pmf_supported)"
    log "watch: EC anomaly confirmed stapm_cur=${stapm:-?} throttler=${throttler:-?} socket_mw=${socket:-?} temp=${temp_state#*:}mc pmf_supported=${pmf_sup:-missing} power=${power}"
    if [ "$pmf_sup" = "1" ]; then
        rc=0
        if sset debug.phx_pmf_dytc_reassert 1; then
            log "watch: PMF DYTC DUAP reassert triggered"
        else
            rc=$?
            log "WARN: watch: debug.phx_pmf_dytc_reassert=1 failed (rc=$rc)"
        fi
        if [ "$PMF_WRITE_GAP_S" -gt 0 ]; then
            sleep "$PMF_WRITE_GAP_S"
        fi
        rc=0
        if sset debug.phx_pmf_alib_mw "$PMF_AC_LIMIT_MW"; then
            log "watch: PMF ALIB(0x0C) equalized limit -> ${PMF_AC_LIMIT_MW}mW"
        else
            rc=$?
            log "WARN: watch: debug.phx_pmf_alib_mw=${PMF_AC_LIMIT_MW} failed (rc=$rc)"
        fi
    else
        if [ "$PMF_W_MISSING_LOGGED" = "0" ]; then
            log "watch: debug.phx_pmf_supported=${pmf_sup:-missing}; graceful degradation: log + CPPC peak shaving only"
            PMF_W_MISSING_LOGGED=1
        fi
    fi
}

run_watch_loop() {
    PMF_W_APPLIED_POWER=""
    PMF_W_BAD_SAMPLES=0
    PMF_W_HEAL_COUNT=0
    PMF_W_BACKOFF=0
    PMF_W_LAST_HEAL_TS=0
    PMF_W_BACKOFF_TS=0
    PMF_W_HOT_LOGGED=0
    PMF_W_MISSING_LOGGED=0
    PMF_W_CLIFF_ACTIVE=0
    PMF_W_AC_CPPC_MAX="$(pmf_ac_cppc_max)"
    local poll=0 max_polls="${PHX_TUNE_WATCH_MAX_POLLS:-0}"
    if ! is_int "$max_polls" || [ "$max_polls" -lt 0 ]; then max_polls=0; fi
    local wmode="read-only"
    [ "$PMF_WATCH_WRITE" = "1" ] && wmode="write"
    log "watch: started mode=${wmode} poll=${PMF_POLL_S}s floor=${PMF_STAPM_FLOOR_W}W load_min=${PMF_LOAD_MIN_MW}mW(ignored) ceil=${PMF_THERM_CEIL_C}C ac_limit=${PMF_AC_LIMIT_MW}mW batt_limit=${PMF_BATT_LIMIT_MW}mW ac_cppc=${PMF_W_AC_CPPC_MAX} batt_cppc=${CPPC_BATT_MAX} backoff_cppc=${PMF_BACKOFF_CPPC_MAX} streak=${PMF_ANOMALY_STREAK} cooldown=${PMF_HEAL_COOLDOWN_S}s backoff=${PMF_BACKOFF_S}s write=${PMF_WATCH_WRITE}"
    if [ "$PMF_WATCH_WRITE" != "1" ]; then
        log "watch: read-only diagnostic mode (PMF_WATCH_WRITE=0): SPL cliff logging only, no sysctl writes"
    fi
    while :; do
        if [ "$max_polls" -gt 0 ] && [ "$poll" -ge "$max_polls" ]; then
            log "watch: max polls (${max_polls}) reached; exiting"
            break
        fi
        if [ -e "$KILL_SWITCH" ]; then
            log "watch: kill switch present ($KILL_SWITCH); exiting"
            break
        fi
        poll=$((poll + 1))
        local now stapm throttler socket spl stapm_low cliff
        now="$(date +%s 2>/dev/null || echo 0)"
        is_int "$now" || now=0
        stapm="$(sget debug.phx_pm_stapm_cur_mw)"
        throttler="$(sget debug.phx_pm_throttler)"
        socket="$(sget debug.phx_pm_socket_mw)"

        # Item 267 cliff criterion: SPL bit (throttler & 0x1) AND stapm_cur < floor, regardless of
        # socket_mw. throttler == 0 (even with low stapm_cur) is a smooth recovery ramp, not a cliff.
        spl=0
        stapm_low=0
        cliff=0
        if is_int "$throttler" && [ $((throttler & 1)) -ne 0 ]; then spl=1; fi
        if is_int "$stapm" && [ "$stapm" -lt "$PMF_STAPM_FLOOR_W" ]; then stapm_low=1; fi
        if [ "$spl" = "1" ] && [ "$stapm_low" = "1" ]; then cliff=1; fi

        if [ "$cliff" = "1" ]; then
            PMF_W_BAD_SAMPLES=$((PMF_W_BAD_SAMPLES + 1))
        else
            PMF_W_BAD_SAMPLES=0
            if [ "$PMF_W_CLIFF_ACTIVE" = "1" ]; then
                log "watch: SPL cliff cleared (stapm_cur=${stapm:-?} throttler=${throttler:-?} socket_mw=${socket:-?})"
                PMF_W_CLIFF_ACTIVE=0
            fi
        fi

        if [ "$PMF_WATCH_WRITE" != "1" ]; then
            # Default read-only diagnostic mode: report a confirmed cliff episode once and never write.
            if [ "$cliff" = "1" ] && [ "$PMF_W_CLIFF_ACTIVE" = "0" ] && [ "$PMF_W_BAD_SAMPLES" -ge "$PMF_ANOMALY_STREAK" ]; then
                log "watch: SPL cliff detected stapm_cur=${stapm:-?} throttler=${throttler:-?} socket_mw=${socket:-?} (read-only PMF_WATCH_WRITE=0; no heal)"
                PMF_W_CLIFF_ACTIVE=1
            fi
        else
            # Explicit opt-in write mode (PMF_WATCH_WRITE=1): legacy heal semantics, fixed cliff
            # criterion (no socket_mw gate), thermal ceiling, cooldown and CPPC backoff.
            local power temp_state blocked
            power="$(pmf_power_source)"
            temp_state="$(pmf_temp_state)"
            blocked=0
            case "$temp_state" in
                hot:*)
                    if [ "$PMF_W_HOT_LOGGED" = "0" ]; then
                        log "watch: thermal guard active temp_mc=${temp_state#hot:} >= ceil_c=${PMF_THERM_CEIL_C}; suppressing all watch writes"
                        PMF_W_HOT_LOGGED=1
                    fi
                    blocked=1
                    PMF_W_BAD_SAMPLES=0 ;;
                unknown)
                    if [ "$PMF_W_HOT_LOGGED" = "0" ]; then
                        log "watch: thermal sensors unavailable; suppressing all watch writes (fail-closed)"
                        PMF_W_HOT_LOGGED=1
                    fi
                    blocked=1
                    PMF_W_BAD_SAMPLES=0 ;;
                *)
                    PMF_W_HOT_LOGGED=0 ;;
            esac

            if [ "$blocked" = "0" ]; then
                if [ -z "$PMF_W_APPLIED_POWER" ]; then
                    if [ "$power" = "batt" ]; then
                        pmf_apply_battery_profile "initial battery"
                        PMF_W_APPLIED_POWER="batt"
                    else
                        PMF_W_APPLIED_POWER="ac"
                    fi
                elif [ "$power" != "$PMF_W_APPLIED_POWER" ]; then
                    if [ "$power" = "batt" ]; then
                        pmf_apply_battery_profile "AC->battery"
                        PMF_W_APPLIED_POWER="batt"
                        PMF_W_BAD_SAMPLES=0
                        PMF_W_HEAL_COUNT=0
                        PMF_W_BACKOFF=0
                        PMF_W_LAST_HEAL_TS=0
                    else
                        pmf_apply_ac_profile "battery->AC"
                        PMF_W_APPLIED_POWER="ac"
                        PMF_W_BAD_SAMPLES=0
                        PMF_W_HEAL_COUNT=0
                        PMF_W_BACKOFF=0
                        PMF_W_LAST_HEAL_TS=0
                    fi
                fi

                if [ "$power" = "ac" ]; then
                    if [ "$cliff" = "1" ]; then
                        if [ "$PMF_W_BAD_SAMPLES" -ge "$PMF_ANOMALY_STREAK" ]; then
                            PMF_W_BAD_SAMPLES=0
                            PMF_W_CLIFF_ACTIVE=1
                            if [ "$PMF_W_BACKOFF" = "1" ]; then
                                if is_int "$stapm" && [ "$stapm" -ge "$PMF_RECOVER_W" ]; then
                                    pmf_recover_backoff "stapm_cur=${stapm}W >= ${PMF_RECOVER_W}W"
                                elif [ "$now" -ge "$PMF_W_LAST_HEAL_TS" ] && [ $((now - PMF_W_LAST_HEAL_TS)) -ge "$PMF_BACKOFF_S" ]; then
                                    pmf_heal_attempt "$stapm" "$throttler" "$socket" "$temp_state" "$power"
                                    PMF_W_LAST_HEAL_TS="$now"
                                fi
                            elif [ "$now" -ge "$PMF_W_LAST_HEAL_TS" ] && [ $((now - PMF_W_LAST_HEAL_TS)) -ge "$PMF_HEAL_COOLDOWN_S" ]; then
                                pmf_heal_attempt "$stapm" "$throttler" "$socket" "$temp_state" "$power"
                                PMF_W_HEAL_COUNT=$((PMF_W_HEAL_COUNT + 1))
                                PMF_W_LAST_HEAL_TS="$now"
                                if [ "$PMF_W_HEAL_COUNT" -ge 3 ] && is_int "$stapm" && [ "$stapm" -lt "$PMF_BACKOFF_W" ]; then
                                    log "watch: EC still at stapm_cur=${stapm}W < ${PMF_BACKOFF_W}W after ${PMF_W_HEAL_COUNT} heal attempts; entering backoff and setting CPPC max ${PMF_BACKOFF_CPPC_MAX}"
                                    PMF_W_BACKOFF=1
                                    PMF_W_BACKOFF_TS="$now"
                                    pmf_set_cppc_max "$PMF_BACKOFF_CPPC_MAX" "EC backoff"
                                fi
                            fi
                        fi
                    else
                        if [ "$PMF_W_BACKOFF" = "1" ]; then
                            if is_int "$stapm" && [ "$stapm" -ge "$PMF_RECOVER_W" ]; then
                                pmf_recover_backoff "stapm_cur=${stapm}W >= ${PMF_RECOVER_W}W"
                            elif [ "$now" -ge "$PMF_W_BACKOFF_TS" ] && [ $((now - PMF_W_BACKOFF_TS)) -ge "$PMF_BACKOFF_S" ]; then
                                pmf_recover_backoff "idle for $((now - PMF_W_BACKOFF_TS))s >= ${PMF_BACKOFF_S}s backoff"
                            fi
                        elif [ "$PMF_W_HEAL_COUNT" -gt 0 ]; then
                            PMF_W_HEAL_COUNT=0
                        fi
                    fi
                fi
            fi
        fi
        sleep "$PMF_POLL_S"
    done
    log "watch: done"
}

# Ensure log is readable without root
touch "$LOG" 2>/dev/null && chmod 0644 "$LOG" 2>/dev/null || true

log "start (pid=$$ dry_run=$DRY_RUN conf=$CONF)"

if [ -e "$KILL_SWITCH" ]; then
    log "kill switch present ($KILL_SWITCH): exiting without changes"
    exit 0
fi

if [ "$(sget kern.safeboot)" = "1" ]; then
    log "safe boot detected: exiting without changes"
    exit 0
fi

load_conf
if [ "$PM_GFX_MIN" -ne 0 ] && [ "$PM_GFX_MAX" -ne 0 ] && [ "$PM_GFX_MIN" -gt "$PM_GFX_MAX" ]; then
    log "WARN: PM_GFX_MIN=$PM_GFX_MIN exceeds PM_GFX_MAX=$PM_GFX_MAX; keeping 0"
    PM_GFX_MIN=0
fi
if [ "$CPPC_EPP" -lt 96 ] && [ "$UNSAFE_EPP" != "1" ]; then
    log "ERROR: CPPC_EPP=$CPPC_EPP violates safe minimum 96; forcing 128"
    CPPC_EPP=128
fi
if ! v2_gate_present; then
    V2_MODE="legacy"
    log "v2 gate: $V2_GATE absent: keeping the legacy state==1 gate"
elif load_v2_gate; then
    log "v2 gate configured: tool=$V2_TOOL config=$V2_CONFIG"
else
    V2_MODE="refuse"
    log "WARN: unusable v2 gate path $V2_GATE: skipping GPU PM (CPPC stays independent)"
fi
log "target config: PM_CG=$PM_CG PM_MODE=$PM_MODE PM_GFX_MIN=$PM_GFX_MIN PM_GFX_MAX=$PM_GFX_MAX CPPC_ENABLE=$CPPC_ENABLE CPPC_BOOST=$CPPC_BOOST CPPC_MIN=$CPPC_MIN CPPC_MAX=$CPPC_MAX CPPC_EPP=$CPPC_EPP PHX_SDMA_UNHALT=$PHX_SDMA_UNHALT PHX_GFXOFF=$PHX_GFXOFF PMF_WATCH=$PMF_WATCH PMF_WATCH_WRITE=$PMF_WATCH_WRITE DYTC_BOOT_MODE=${DYTC_BOOT_MODE:-keep}"

if [ "$DRY_RUN" = "1" ]; then
    sset debug.phx_pm_gfx_max "$PM_GFX_MAX"
    [ "$PM_GFX_MIN" -ne 0 ] && sset debug.phx_pm_gfx_min "$PM_GFX_MIN"
    sset debug.phx_pm_cg "$PM_CG"
    sset debug.phx_pm_mode "$PM_MODE"
    [ "$CPPC_ENABLE" = "1" ] && sset debug.phx_cppc_enable 1
    sset debug.phx_cppc_boost "$CPPC_BOOST"
    sset debug.phx_cppc_min "$CPPC_MIN"
    sset debug.phx_cppc_max "$CPPC_MAX"
    sset debug.phx_cppc_epp "$CPPC_EPP"
    sset debug.phx_cppc_apply 1
    plan_gfxoff_optin_dry_run
    if dytc_val="$(dytc_boot_reassert_word "$DYTC_BOOT_MODE")"; then
        log "DRY_RUN: would write debug.phx_pmf_dytc_reassert=$dytc_val once at boot (after the v2 gate/fault checks; requires debug.phx_pmf_supported=1 and debug.phx_pmf_disarmed=0)"
    fi
    log "dry-run complete"
    exit 0
fi

if [ "$(id -u)" -ne 0 ]; then
    log "ERROR: must run as root"
    exit 1
fi

# Wait for phxboot to finish (it removes its pending marker), WindowServer to be up and the kext
# sysctls to register. Without them the wait times out and what is missing is skipped below.
waited=0
while [ "$waited" -lt "$WAIT_MAX_S" ]; do
    if [ -e "$KILL_SWITCH" ]; then
        log "kill switch appeared during wait: exiting"
        exit 0
    fi
    pm_state="$(sget debug.phx_pm_state)"
    cppc_sup="$(sget debug.phx_cppc_supported)"
    if [ ! -e "$PHXBOOT_MARK" ] && pgrep -qx WindowServer && [ "$pm_state" = "1" ] && [ -n "$cppc_sup" ]; then
        break
    fi
    sleep 2
    waited=$((waited + 2))
done

# The loop can end on its time limit right after the switch appeared, without another look.
if [ -e "$KILL_SWITCH" ]; then
    log "kill switch appeared during wait: exiting"
    exit 0
fi

log "post-wait (${waited}s): phxboot_pending=$([ -e "$PHXBOOT_MARK" ] && echo 1 || echo 0) ws=$(pgrep -x WindowServer | head -n1 || echo none) pm_state=$(sget debug.phx_pm_state) cppc_supported=$(sget debug.phx_cppc_supported)"

# ---- 1. Apply #14 GPU SMU PM safely with post-apply health verification & auto-revert ----
# The counters are compared before and after; one a kext does not export reads as 0 and never trips.
pm_state="$(sget debug.phx_pm_state)"
if [ "$pm_state" = "1" ] && v2_gate; then
    GATE_OK=1
    ws_before="$(pgrep -x WindowServer | head -n1 || echo 0)"
    err_before="$(sget debug.phx_pm_errors)"; err_before="${err_before:-0}"
    hang_before="$(sget debug.phx_hang_kills)"; hang_before="${hang_before:-0}"
    uma_before="$(sget debug.phx_uma_vram_faults)"; uma_before="${uma_before:-0}"
    zc_before="$(sget debug.phxfb_zc_faults)"; zc_before="${zc_before:-0}"

    if [ "$err_before" != "0" ] || [ "$hang_before" != "0" ] || [ "$uma_before" != "0" ] || [ "$zc_before" != "0" ]; then
        log "WARN: skipping GPU PM due to non-zero pre-existing faults (pm_err=$err_before hangs=$hang_before uma=$uma_before zc=$zc_before)"
    else
        sset debug.phx_pm_gfx_max "$PM_GFX_MAX" || log "WARN: failed setting debug.phx_pm_gfx_max"
        if [ "$PM_GFX_MIN" -ne 0 ]; then
            sset debug.phx_pm_gfx_min "$PM_GFX_MIN" || log "WARN: failed setting debug.phx_pm_gfx_min"
        fi
        sset debug.phx_pm_cg "$PM_CG"           || log "WARN: failed setting debug.phx_pm_cg"
        sset debug.phx_pm_mode "$PM_MODE"       || log "WARN: failed setting debug.phx_pm_mode"
        sleep "$GUARD_S"
        ws_after="$(pgrep -x WindowServer | head -n1 || echo 0)"
        err_after="$(sget debug.phx_pm_errors)"; err_after="${err_after:-0}"
        hang_after="$(sget debug.phx_hang_kills)"; hang_after="${hang_after:-0}"
        uma_after="$(sget debug.phx_uma_vram_faults)"; uma_after="${uma_after:-0}"
        zc_after="$(sget debug.phxfb_zc_faults)"; zc_after="${zc_after:-0}"

        if [ "$ws_after" != "$ws_before" ] || [ "$err_after" -gt "$err_before" ] || [ "$hang_after" -gt "$hang_before" ] || [ "$uma_after" -gt "$uma_before" ] || [ "$zc_after" -gt "$zc_before" ]; then
            log "ERROR: GPU PM health guard tripped (ws $ws_before->$ws_after err $err_before->$err_after hang $hang_before->$hang_after uma $uma_before->$uma_after zc $zc_before->$zc_after); reverting cg=0 mode=0 gfx_max=0"
            sset debug.phx_pm_gfx_max 0 || true
            if [ "$PM_GFX_MIN" -ne 0 ]; then
                sset debug.phx_pm_gfx_min 0 || true
            fi
            sset debug.phx_pm_mode 0 || true
            sset debug.phx_pm_cg 0 || true
        else
            log "GPU PM OK: cg=$(sget debug.phx_pm_cg)/state=$(sget debug.phx_pm_cg_state) mode=$(sget debug.phx_pm_mode) range=$(sget debug.phx_pm_hardmin)..$(sget debug.phx_pm_softmax)MHz gfxclk=$(sget debug.phx_pm_gfxclk)MHz busy=$(sget debug.phx_pm_busy)% socket=$(sget debug.phx_pm_socket_mw)mW vdd=$(sget debug.phx_pm_vdd_mw)mW throt=$(sget debug.phx_pm_throttler)"
        fi
    fi
else
    log "WARN: GPU PM skipped (pm_state=${pm_state:-missing} or the v2 startup gate refused)"
fi

# ---- 2. Apply #21 PhxCPPC safely ----
cppc_sup="$(sget debug.phx_cppc_supported)"
if [ "$cppc_sup" = "1" ] && [ "$CPPC_ENABLE" = "1" ]; then
    if [ "$(sget debug.phx_cppc_enable)" != "1" ]; then
        sset debug.phx_cppc_enable 1 || log "WARN: failed enabling debug.phx_cppc_enable"
    fi
    if [ "$(sget debug.phx_cppc_enable)" = "1" ]; then
        sset debug.phx_cppc_boost "$CPPC_BOOST" || log "WARN: failed setting debug.phx_cppc_boost"
        sset debug.phx_cppc_min "$CPPC_MIN"     || log "WARN: failed setting debug.phx_cppc_min"
        sset debug.phx_cppc_max "$CPPC_MAX"     || log "WARN: failed setting debug.phx_cppc_max"
        sset debug.phx_cppc_epp "$CPPC_EPP"     || log "WARN: failed setting debug.phx_cppc_epp"
        sset debug.phx_cppc_apply 1             || log "WARN: failed applying PhxCPPC request"
        log "CPU CPPC OK: enable=$(sget debug.phx_cppc_enable) boost=$(sget debug.phx_cppc_boost) min=$(sget debug.phx_cppc_min) max=$(sget debug.phx_cppc_max) epp=$(sget debug.phx_cppc_epp)"
    else
        log "WARN: debug.phx_cppc_enable did not become 1; skipped apply"
    fi
else
    log "INFO: PhxCPPC skipped (supported=${cppc_sup:-missing}, CPPC_ENABLE=$CPPC_ENABLE)"
fi

# ---- 3. Optional one-shot boot DYTC mode (DYTC_BOOT_MODE; default keep) ----
apply_dytc_boot_mode

# ---- 4. Optional boot-persistent SDMA0 unhalt + GFXOFF (default off) ----
if optin_enabled; then
    if ! run_gfxoff_optin; then
        log "ERROR: GFXOFF/SDMA opt-in failed; base PM/CPPC tuning remains applied, opt-in disabled/restored"
        log "done"
        exit 1
    fi
fi

# ---- 5. Optional resident PMF/EC guard (--watch; PMF_WATCH=1 by default) ----
if [ "$WATCH" = "1" ]; then
    if [ "$PMF_WATCH" = "1" ]; then
        run_watch_loop
    else
        log "watch: disabled by PMF_WATCH=0"
    fi
fi

log "done"
exit 0
