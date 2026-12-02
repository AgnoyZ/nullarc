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
            CPPC_EPP)    in_range "$val" -1 255  && CPPC_EPP="$val"    || log "WARN: CPPC_EPP out of range: $val" ;;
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
if ! v2_gate_present; then
    V2_MODE="legacy"
    log "v2 gate: $V2_GATE absent: keeping the legacy state==1 gate"
elif load_v2_gate; then
    log "v2 gate configured: tool=$V2_TOOL config=$V2_CONFIG"
else
    V2_MODE="refuse"
    log "WARN: unusable v2 gate path $V2_GATE: skipping GPU PM (CPPC stays independent)"
fi
log "target config: PM_CG=$PM_CG PM_MODE=$PM_MODE PM_GFX_MAX=$PM_GFX_MAX CPPC_ENABLE=$CPPC_ENABLE CPPC_BOOST=$CPPC_BOOST CPPC_MIN=$CPPC_MIN CPPC_MAX=$CPPC_MAX CPPC_EPP=$CPPC_EPP"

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

log "done"
exit 0
