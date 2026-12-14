#!/bin/bash
# Boot-time zero-copy bring-up for nullarc P0 R3 on Phoenix / Hawk Point (Radeon 780M).
# Enables the three-layer zero-copy path by writing ONLY these sysctls:
#   debug.phx_surfshare, debug.nvaccel_iop_flip, debug.phxfb_zerocopy
# It never writes NVRAM (phxfb-boot), EFI, kexts or SIP.
# Kill switch: touch /Users/Shared/gpu/phxzc-off  (runtime watchdog also writes it on a fault trip).
# Hardware cursor kill switch: touch /Users/Shared/gpu/phxhwcursor-off (independent of zero-copy;
# after ZEROCOPY OK this sets debug.phxfb_hwcursor=1 when the OID exists and the file is absent).
# Its own progress marker /var/db/phxzc.pending makes a crash fail closed on the next boot.
# PHX_ZC_DRY_RUN=1 logs the writes without making them; PHX_ZC_* override the paths (tests).
#
# Zero-copy is gated, in order, on:
#   * this boot being an M2 (PhxAMDFB + NMXAccel) desktop with the zerocopy sysctls registered,
#   * the installed v2 startup gate (/Users/Shared/phx-v2/startup/pm-gate.conf): boot-state 0 then
#     --pm-ready 0. A gate path that is absent keeps the legacy behaviour; a gate path that exists but
#     is unusable fails closed (skip, never fall back). A kill switch appearing during the gate skips.
set -u

KILL_SWITCH="${PHX_ZC_OFF:-/Users/Shared/gpu/phxzc-off}"
# Layer-3 async zero-copy has its own kill switch so it can be dropped alone, keeping sync zero-copy.
ASYNC_KILL_SWITCH="${PHX_ZC_ASYNC_OFF:-/Users/Shared/gpu/phxzc-async-off}"
# Hardware cursor has its own kill switch so it can be dropped alone, keeping zero-copy running.
HWCURSOR_KILL_SWITCH="${PHX_ZC_HWCURSOR_OFF:-/Users/Shared/gpu/phxhwcursor-off}"
ZC_MARK="${PHX_ZC_MARK:-/var/db/phxzc.pending}"
PHXBOOT_MARK="${PHX_ZC_PHXBOOT_MARK:-/var/db/phxboot.pending}"
LOG="${PHX_ZC_LOG:-/var/log/phx-zerocopy.log}"
DR="${PHX_ZC_DR:-/Library/Logs/DiagnosticReports}"
WAIT_MAX_S="${PHX_ZC_WAIT_MAX:-180}"
GUARD_S="${PHX_ZC_GUARD_S:-3}"
WATCH_INTERVAL_S="${PHX_ZC_WATCH_INTERVAL:-15}"
WATCH_MAX_S="${PHX_ZC_WATCH_MAX:-0}"
DRY_RUN="${PHX_ZC_DRY_RUN:-0}"
V2_GATE="${PHX_ZC_V2_GATE:-/Users/Shared/phx-v2/startup/pm-gate.conf}"
V2_PYTHON="${PHX_ZC_V2_PYTHON:-/usr/bin/python3}"
SYSCTL_BIN="${PHX_ZC_SYSCTL_BIN:-/usr/sbin/sysctl}"
IOREG_BIN="${PHX_ZC_IOREG_BIN:-/usr/sbin/ioreg}"
PGREP_BIN="${PHX_ZC_PGREP_BIN:-/usr/bin/pgrep}"

V2_TOOL=""
V2_CONFIG=""
# legacy: no gate path at all; v2: a valid gate file; refuse: a gate path exists but is unusable
V2_MODE="legacy"

STOP_REQ=0
trap 'STOP_REQ=1' TERM INT

log() {
    local ts
    ts="$(date '+%F %T')"
    printf '%s [phx-zerocopy] %s\n' "$ts" "$*" >>"$LOG" 2>/dev/null || true
    printf '%s [phx-zerocopy] %s\n' "$ts" "$*"
}

is_int() {
    case "$1" in
        ''|'-') return 1 ;;
        -* ) case "${1#-}" in *[!0-9]*) return 1 ;; esac ;;
        *  ) case "$1" in *[!0-9]*) return 1 ;; esac ;;
    esac
    return 0
}

# Sleep that a SIGTERM/SIGINT can interrupt, so launchd's exit timeout does not hang.
sleep_intr() {
    local spid
    sleep "$1" &
    spid=$!
    if [ "$STOP_REQ" = 1 ]; then
        kill "$spid" 2>/dev/null
    fi
    wait "$spid" 2>/dev/null
    if [ "$STOP_REQ" = 1 ]; then
        kill "$spid" 2>/dev/null
    fi
    return 0
}

sget() {
    "$SYSCTL_BIN" -n "$1" 2>/dev/null || echo ""
}

sset() {
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY_RUN: sysctl -w $1=$2"
        return 0
    fi
    "$SYSCTL_BIN" -w "$1=$2" >/dev/null 2>&1
}

disable_zerocopy() {
    # Drop Layer-3 async flip first when the OID exists, so sync zero-copy teardown is clean.
    if "$SYSCTL_BIN" -n debug.phxfb_zc_async >/dev/null 2>&1; then
        sset debug.phxfb_zc_async 0 || true
    fi
    sset debug.phxfb_zerocopy 0 || true
    sset debug.nvaccel_iop_flip 0 || true
    sset debug.phx_surfshare 0 || true
    # Hardware cursor is independent of zero-copy: drop it on any rollback, guarded by OID presence.
    if "$SYSCTL_BIN" -n debug.phxfb_hwcursor >/dev/null 2>&1; then
        sset debug.phxfb_hwcursor 0 || true
    fi
}

count_ws_reports() {
    local n=0 f
    [ -d "$DR" ] || { echo 0; return 0; }
    for f in "$DR"/WindowServer[-_]*.ips "$DR"/WindowServer[-_]*.spin; do
        [ -f "$f" ] || continue
        n=$((n + 1))
    done
    echo "$n"
}

# A gate path is present when anything occupies it, including a dangling symlink (`-e` is false there).
v2_gate_present() {
    [ -e "$V2_GATE" ] || [ -L "$V2_GATE" ]
}

# The v2 package installs this root-owned KEY=value file (never sourced) naming the startup tool and
# the config. A missing file keeps the legacy behaviour; a file that names anything but two absolute,
# existing, whitespace-free paths is refused, never half-applied and never silently downgraded.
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

# `--boot-state`: 0 ready (this boot's startup finished), 1 failed. Only 0 proceeds. Pending/unknown
# states are retried for the wait budget then skipped. A failed startup skips immediately.
v2_gate() {
    if [ "$V2_MODE" = "refuse" ]; then
        log "v2 gate: unusable gate path $V2_GATE; skipping zero-copy"
        return 1
    fi
    if [ "$V2_MODE" != "v2" ]; then
        log "v2 gate: no v2 startup gate configured; proceeding"
        return 0
    fi
    local waited=0 rc=2 out
    while :; do
        if [ -e "$KILL_SWITCH" ] || [ "$STOP_REQ" = 1 ]; then
            log "kill switch/stop during the v2 gate: exiting"
            exit 0
        fi
        out="$("$V2_PYTHON" -B "$V2_TOOL" --config "$V2_CONFIG" --boot-state 2>&1)"; rc=$?
        case "$rc" in
            0|1) break ;;
        esac
        [ "$waited" -ge "$WAIT_MAX_S" ] && break
        sleep_intr 1
        waited=$((waited + 1))
    done
    if [ "$rc" -ne 0 ]; then
        log "v2 gate: this boot's startup is not ready (boot-state rc=$rc): $out; skipping zero-copy"
        return 1
    fi
    log "v2 gate: boot-state ready: $out"
    out="$("$V2_PYTHON" -B "$V2_TOOL" --config "$V2_CONFIG" --pm-ready 2>&1)"; rc=$?
    if [ "$rc" -ne 0 ]; then
        log "v2 gate: --pm-ready rc=$rc: $out; skipping zero-copy"
        return 1
    fi
    log "v2 gate: pm-ready: $out"
    return 0
}

# Ensure the log is readable without root.
touch "$LOG" 2>/dev/null && chmod 0644 "$LOG" 2>/dev/null || true

log "start (pid=$$ dry_run=$DRY_RUN gate=$V2_GATE)"

# ---- startup guards (before any wait) ----
if [ -e "$KILL_SWITCH" ]; then
    log "kill switch present ($KILL_SWITCH): exiting without changes"
    exit 0
fi

if [ "$(sget kern.safeboot)" = "1" ]; then
    log "safe boot detected: exiting without changes"
    exit 0
fi

if [ -e "$ZC_MARK" ]; then
    log "ERROR: previous attempt did not finish ($ZC_MARK present); failing closed"
    disable_zerocopy
    touch "$KILL_SWITCH"
    rm -f "$ZC_MARK"
    [ "$DRY_RUN" = "1" ] || sync
    exit 0
fi

if [ "$DRY_RUN" != "1" ] && [ "$(id -u)" -ne 0 ]; then
    log "ERROR: must run as root"
    exit 1
fi

# Resolve the v2 gate once, before waiting on hardware.
if ! v2_gate_present; then
    V2_MODE="legacy"
elif load_v2_gate; then
    log "v2 gate configured: tool=$V2_TOOL config=$V2_CONFIG"
else
    V2_MODE="refuse"
    log "WARN: unusable v2 gate path $V2_GATE: zero-copy will be skipped"
fi

# ---- wait for the M2 desktop and the zerocopy sysctls ----
waited=0
ready=0
while [ "$waited" -lt "$WAIT_MAX_S" ]; do
    if [ -e "$KILL_SWITCH" ] || [ "$STOP_REQ" = 1 ]; then
        log "kill switch/stop appeared during wait: exiting"
        exit 0
    fi
    iop_ok="$(sget debug.nvaccel_iop_ok)"
    if [ ! -e "$PHXBOOT_MARK" ] \
        && "$PGREP_BIN" -qx WindowServer 2>/dev/null \
        && "$IOREG_BIN" -rc PhxAMDFB -d0 2>/dev/null | grep -q PhxAMDFB \
        && "$IOREG_BIN" -rc NMXAccel -d0 2>/dev/null | grep -q NMXAccel \
        && [ -n "$(sget debug.phx_surfshare)" ] \
        && [ -n "$(sget debug.nvaccel_iop_flip)" ] \
        && [ -n "$(sget debug.phxfb_zerocopy)" ] \
        && is_int "$iop_ok" && [ "$iop_ok" -gt 0 ]; then
        ready=1
        break
    fi
    sleep_intr 1
    waited=$((waited + 1))
done

if [ -e "$KILL_SWITCH" ] || [ "$STOP_REQ" = 1 ]; then
    log "kill switch/stop appeared during wait: exiting"
    exit 0
fi

if [ "$ready" != 1 ]; then
    log "INFO: PhxAMDFB/WindowServer/zerocopy sysctls not ready after ${waited}s; skipping zero-copy (NOT setting phxzc-off)"
    exit 0
fi

log "hardware ready after ${waited}s: iop_ok=$(sget debug.nvaccel_iop_ok) ws=$("$PGREP_BIN" -x WindowServer 2>/dev/null | head -n1)"

# ---- gate on the v2 startup (only when a gate path is present) ----
if v2_gate_present; then
    if ! v2_gate; then
        log "v2 gate skipped zero-copy (NOT setting phxzc-off)"
        exit 0
    fi
fi

# ---- pre-enable fault check ----
zc_before="$(sget debug.phxfb_zc_faults)"
hang_before="$(sget debug.phx_hang_kills)"; hang_before="${hang_before:-0}"
uma_before="$(sget debug.phx_uma_vram_faults)"; uma_before="${uma_before:-0}"
if [ "$zc_before" != "0" ] || [ "$hang_before" != "0" ] || [ "$uma_before" != "0" ]; then
    log "WARN: skipping zero-copy due to non-zero pre-existing faults (zc=$zc_before hang=$hang_before uma=$uma_before)"
    exit 0
fi

# ---- enable + guard window ----
ws_before="$("$PGREP_BIN" -x WindowServer 2>/dev/null | head -n1 || echo 0)"; ws_before="${ws_before:-0}"
ips_before="$(count_ws_reports)"
touch "$ZC_MARK"
[ "$DRY_RUN" = "1" ] || sync

log "enabling zero-copy: surfshare=1 iop_flip=1 zerocopy=1 (ws=$ws_before wsreports=$ips_before)"
sset debug.phx_surfshare 1
sset debug.nvaccel_iop_flip 1
sset debug.phxfb_zerocopy 1

gwaited=0
while :; do
    if [ "$STOP_REQ" = 1 ]; then
        log "stop requested during guard: exiting"
        rm -f "$ZC_MARK"
        exit 0
    fi
    if [ -e "$KILL_SWITCH" ]; then
        disable_zerocopy
        log "kill switch appeared during guard: zero-copy disabled"
        rm -f "$ZC_MARK"
        exit 0
    fi
    ws_now="$("$PGREP_BIN" -x WindowServer 2>/dev/null | head -n1 || echo 0)"; ws_now="${ws_now:-0}"
    ips_now="$(count_ws_reports)"
    zc_now="$(sget debug.phxfb_zc_faults)"
    hang_now="$(sget debug.phx_hang_kills)"; hang_now="${hang_now:-0}"
    uma_now="$(sget debug.phx_uma_vram_faults)"; uma_now="${uma_now:-0}"
    trip=""
    [ "$ws_now" != "$ws_before" ] && trip="$trip ws=$ws_before->$ws_now"
    is_int "$ips_now" && [ "$ips_now" -gt "$ips_before" ] && trip="$trip wsreports=$ips_before->$ips_now"
    [ "$zc_now" != "0" ] && trip="$trip zc_faults=$zc_now"
    is_int "$hang_now" && is_int "$hang_before" && [ "$hang_now" -gt "$hang_before" ] && trip="$trip hang=$hang_before->$hang_now"
    is_int "$uma_now" && is_int "$uma_before" && [ "$uma_now" -gt "$uma_before" ] && trip="$trip uma=$uma_before->$uma_now"
    if [ -n "$trip" ]; then
        log "ERROR: guard tripped ($trip); reverting 0/0/0 and writing kill switch"
        disable_zerocopy
        touch "$KILL_SWITCH"
        rm -f "$ZC_MARK"
        [ "$DRY_RUN" = "1" ] || sync
        exit 1
    fi
    [ "$gwaited" -ge "$GUARD_S" ] && break
    sleep_intr 2
    gwaited=$((gwaited + 2))
done

if [ "$DRY_RUN" != "1" ]; then
    s_surf="$(sget debug.phx_surfshare)"
    s_iop="$(sget debug.nvaccel_iop_flip)"
    s_zc="$(sget debug.phxfb_zerocopy)"
    if [ "$s_surf" != "1" ] || [ "$s_iop" != "1" ] || [ "$s_zc" != "1" ]; then
        log "ERROR: readback not 1/1/1 (surfshare=$s_surf iop_flip=$s_iop zerocopy=$s_zc); reverting and writing kill switch"
        disable_zerocopy
        touch "$KILL_SWITCH"
        rm -f "$ZC_MARK"
        sync
        exit 1
    fi
fi

rm -f "$ZC_MARK"
[ "$DRY_RUN" = "1" ] || sync
log "ZEROCOPY OK: surfshare=$(sget debug.phx_surfshare) iop_flip=$(sget debug.nvaccel_iop_flip) zerocopy=$(sget debug.phxfb_zerocopy) iop_ok=$(sget debug.nvaccel_iop_ok) zc_flips=$(sget debug.phxfb_zc_flips) zc_faults=$(sget debug.phxfb_zc_faults)"

# ---- Hardware cursor (independent of zero-copy; opt-in via sysctl) ----
# Only touch the OID when the running phxfb kext registers it, so older kexts stay untouched.
if "$SYSCTL_BIN" -n debug.phxfb_hwcursor >/dev/null 2>&1; then
    if [ -e "$HWCURSOR_KILL_SWITCH" ]; then
        sset debug.phxfb_hwcursor 0
        log "INFO: hardware cursor kill switch present ($HWCURSOR_KILL_SWITCH); phxfb_hwcursor=0"
    elif [ -e "$KILL_SWITCH" ]; then
        sset debug.phxfb_hwcursor 0
        log "INFO: kill switch present ($KILL_SWITCH); leaving phxfb_hwcursor=0"
    elif [ "$DRY_RUN" = "1" ]; then
        log "DRY_RUN: enabling hardware cursor (phxfb_hwcursor=1)"
    else
        sset debug.phxfb_hwcursor 1
        h_now="$(sget debug.phxfb_hwcursor)"
        if [ "$h_now" = "1" ]; then
            log "HWCURSOR OK: phxfb_hwcursor=1"
        else
            log "WARN: hardware cursor readback not 1 (phxfb_hwcursor=$h_now); leaving as-is"
        fi
    fi
fi

# ---- Layer-3 async zero-copy (independent of the sync path above) ----
# Never lets an async readback mismatch trip $KILL_SWITCH: proven synchronous zero-copy stays running.
if "$SYSCTL_BIN" -n debug.phxfb_zc_async >/dev/null 2>&1; then
    if [ -e "$ASYNC_KILL_SWITCH" ]; then
        log "INFO: async kill switch present ($ASYNC_KILL_SWITCH); leaving phxfb_zc_async=0"
    elif [ -e "$KILL_SWITCH" ]; then
        log "INFO: kill switch present ($KILL_SWITCH); leaving phxfb_zc_async=0"
    elif [ "$DRY_RUN" = "1" ]; then
        log "DRY_RUN: enabling async zero-copy (phxfb_zc_async=1)"
    else
        sset debug.phxfb_zc_async 1
        a_now="$(sget debug.phxfb_zc_async)"
        a_flips="$(sget debug.nvaccel_iop_async_flips)"
        if [ "$a_now" = "1" ]; then
            log "ASYNC ZEROCOPY OK: phxfb_zc_async=1 (async_flips=$a_flips)"
        else
            log "WARN: async zero-copy readback not 1 (phxfb_zc_async=$a_now); leaving sync zero-copy running"
        fi
    fi
fi

# ---- runtime watchdog (unbounded unless WATCH_MAX_S > 0) ----
wstart=$SECONDS
while :; do
    if [ "$STOP_REQ" = 1 ]; then
        log "stop requested: zero-copy left enabled, exiting cleanly"
        exit 0
    fi
    if [ "$WATCH_MAX_S" -gt 0 ] && [ "$((SECONDS - wstart))" -ge "$WATCH_MAX_S" ]; then
        log "watchdog bound reached (${WATCH_MAX_S}s): exiting cleanly"
        exit 0
    fi
    sleep_intr "$WATCH_INTERVAL_S"
    if [ "$STOP_REQ" = 1 ]; then
        log "stop requested: zero-copy left enabled, exiting cleanly"
        exit 0
    fi
    if [ -e "$KILL_SWITCH" ]; then
        disable_zerocopy
        log "kill switch appeared during watch: zero-copy disabled"
        exit 0
    fi
    if [ -e "$ASYNC_KILL_SWITCH" ] && [ "$(sget debug.phxfb_zc_async)" = "1" ]; then
        sset debug.phxfb_zc_async 0
        log "async kill switch appeared during watch: phxfb_zc_async=0"
    fi
    if [ -e "$HWCURSOR_KILL_SWITCH" ] && [ "$(sget debug.phxfb_hwcursor)" = "1" ]; then
        sset debug.phxfb_hwcursor 0
        log "hardware cursor kill switch appeared during watch: phxfb_hwcursor=0"
    fi
    zc_now="$(sget debug.phxfb_zc_faults)"
    hang_now="$(sget debug.phx_hang_kills)"; hang_now="${hang_now:-0}"
    uma_now="$(sget debug.phx_uma_vram_faults)"; uma_now="${uma_now:-0}"
    ips_now="$(count_ws_reports)"
    trip=""
    [ "$zc_now" != "0" ] && trip="$trip zc_faults=$zc_now"
    is_int "$hang_now" && is_int "$hang_before" && [ "$hang_now" -gt "$hang_before" ] && trip="$trip hang=$hang_before->$hang_now"
    is_int "$uma_now" && is_int "$uma_before" && [ "$uma_now" -gt "$uma_before" ] && trip="$trip uma=$uma_before->$uma_now"
    is_int "$ips_now" && [ "$((ips_now - ips_before))" -ge 2 ] && trip="$trip wsreports=+$((ips_now - ips_before))"
    if [ -n "$trip" ]; then
        log "ERROR: runtime watchdog tripped ($trip); reverting 0/0/0 and writing kill switch"
        disable_zerocopy
        touch "$KILL_SWITCH"
        [ "$DRY_RUN" = "1" ] || sync
        exit 1
    fi
done
