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

for arg in "$@"; do
    case "$arg" in
        --dry-run) DRY_RUN=1 ;;
        --unsafe-epp) UNSAFE_EPP=1 ;;
        -h|--help)
            echo "Usage: phx-power-tune.sh [--dry-run] [--unsafe-epp]"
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
        if ! is_int "$val"; then
            log "WARN: ignoring non-integer $key=$val in $CONF"
            continue
        fi
        case "$key" in
            PM_CG)       in_range "$val" 0 1     && PM_CG="$val"       || log "WARN: PM_CG out of range: $val" ;;
            PM_MODE)     in_range "$val" 0 2     && PM_MODE="$val"     || log "WARN: PM_MODE out of range: $val" ;;
            PM_GFX_MAX)  in_range "$val" 0 4000  && PM_GFX_MAX="$val"  || log "WARN: PM_GFX_MAX out of range: $val" ;;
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
log "target config: PM_CG=$PM_CG PM_MODE=$PM_MODE PM_GFX_MAX=$PM_GFX_MAX CPPC_ENABLE=$CPPC_ENABLE CPPC_BOOST=$CPPC_BOOST CPPC_MIN=$CPPC_MIN CPPC_MAX=$CPPC_MAX CPPC_EPP=$CPPC_EPP PHX_SDMA_UNHALT=$PHX_SDMA_UNHALT PHX_GFXOFF=$PHX_GFXOFF"

if [ "$DRY_RUN" = "1" ]; then
    sset debug.phx_pm_gfx_max "$PM_GFX_MAX"
    sset debug.phx_pm_cg "$PM_CG"
    sset debug.phx_pm_mode "$PM_MODE"
    [ "$CPPC_ENABLE" = "1" ] && sset debug.phx_cppc_enable 1
    sset debug.phx_cppc_boost "$CPPC_BOOST"
    sset debug.phx_cppc_min "$CPPC_MIN"
    sset debug.phx_cppc_max "$CPPC_MAX"
    sset debug.phx_cppc_epp "$CPPC_EPP"
    sset debug.phx_cppc_apply 1
    plan_gfxoff_optin_dry_run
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

# ---- 3. Optional boot-persistent SDMA0 unhalt + GFXOFF (default off) ----
if optin_enabled; then
    if ! run_gfxoff_optin; then
        log "ERROR: GFXOFF/SDMA opt-in failed; base PM/CPPC tuning remains applied, opt-in disabled/restored"
        log "done"
        exit 1
    fi
fi

log "done"
exit 0
