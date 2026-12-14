#!/bin/bash
# Crash-safe M2 re-arm for nullarc on Phoenix / Hawk Point (Radeon 780M).
#
# The kernel PhxAMDFB::takeBootArming() is single-shot: it consumes and deletes
# `nvram phxfb-boot` at boot start, so an early panic/blackscreen automatically
# falls back to the M1 IONDRVFramebuffer on the next boot. This daemon re-arms
# `nvram phxfb-boot=1` ONLY after the running boot is already healthy on M2:
#   PhxAMDFB + NMXAccel + v2 gate + a stable WindowServer + zero faults
#   (+ zero-copy 1/1/1 while it is enabled) for a full stabilization window.
# It re-arms only while the opt-in /Users/Shared/gpu/phxboot-m2 exists and the
# kill switch /Users/Shared/gpu/phxboot-off is absent.
# It never modifies EFI, kexts or SIP; the only side effects are the two NVRAM
# writes (phxfb-boot=1 and IONVRAM-FORCESYNCNOW-PROPERTY=phxfb) and sync.
# PHX_REARM_DRY_RUN=1 logs the writes without making them; PHX_REARM_* override
# the paths (tests).
set -u

M2_FLAG="${PHX_REARM_M2_FLAG:-/Users/Shared/gpu/phxboot-m2}"
BOOT_OFF="${PHX_REARM_BOOT_OFF:-/Users/Shared/gpu/phxboot-off}"
ZC_OFF="${PHX_REARM_ZC_OFF:-/Users/Shared/gpu/phxzc-off}"
PHXBOOT_MARK="${PHX_REARM_PHXBOOT_MARK:-/var/db/phxboot.pending}"
ZC_MARK="${PHX_REARM_ZC_MARK:-/var/db/phxzc.pending}"
LOG="${PHX_REARM_LOG:-/var/log/phx-m2-rearm.log}"
DR="${PHX_REARM_DR:-/Library/Logs/DiagnosticReports}"
WAIT_MAX_S="${PHX_REARM_WAIT_MAX:-180}"
STABLE_S="${PHX_REARM_STABLE_S:-15}"
DRY_RUN="${PHX_REARM_DRY_RUN:-0}"
V2_GATE="${PHX_REARM_V2_GATE:-/Users/Shared/phx-v2/startup/pm-gate.conf}"
V2_PYTHON="${PHX_REARM_V2_PYTHON:-/usr/bin/python3}"
SYSCTL_BIN="${PHX_REARM_SYSCTL_BIN:-/usr/sbin/sysctl}"
IOREG_BIN="${PHX_REARM_IOREG_BIN:-/usr/sbin/ioreg}"
PGREP_BIN="${PHX_REARM_PGREP_BIN:-/usr/bin/pgrep}"
NVRAM_BIN="${PHX_REARM_NVRAM_BIN:-/usr/sbin/nvram}"

V2_TOOL=""
V2_CONFIG=""
# legacy: no gate path at all; v2: a valid gate file; refuse: a gate path exists but is unusable
V2_MODE="legacy"

log() {
    local ts
    ts="$(date '+%F %T')"
    printf '%s [phx-m2-rearm] %s\n' "$ts" "$*" >>"$LOG" 2>/dev/null || true
    printf '%s [phx-m2-rearm] %s\n' "$ts" "$*"
}

is_int() {
    case "$1" in
        ''|'-') return 1 ;;
        -* ) case "${1#-}" in *[!0-9]*) return 1 ;; esac ;;
        *  ) case "$1" in *[!0-9]*) return 1 ;; esac ;;
    esac
    return 0
}

sget() {
    "$SYSCTL_BIN" -n "$1" 2>/dev/null || echo ""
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

# A gate path is present when anything occupies it, including a dangling symlink (`-e` is false there) or a
# non-regular file. Only a definitely absent path may use the legacy behaviour.
v2_gate_present() {
    [ -e "$V2_GATE" ] || [ -L "$V2_GATE" ]
}

# The v2 package installs this root-owned KEY=value file (never sourced) naming the startup tool and the
# config. A missing file keeps the legacy behaviour; a file that names anything but two absolute,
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

# A --boot-state result is transient (retry-worthy) ONLY for a genuinely in-progress
# startup: rc 2 with state "running"/reason "startup-running", or rc 2 with
# state "pending"/reason "no-record" (the once-per-boot journal is not written yet).
# Everything else (failed, unknown, journal-unknown, other-boot, boot-unknown,
# invalid JSON, non-2 exit codes) is terminal and must fail closed without retrying.
v2_boot_state_transient() {
    local rc="$1" out="$2"
    [ "$rc" -eq 2 ] || return 1
    case "$out" in
        *'"reason": "startup-running"'*'"state": "running"'*) return 0 ;;
        *'"state": "running"'*'"reason": "startup-running"'*) return 0 ;;
        *'"reason": "no-record"'*'"state": "pending"'*) return 0 ;;
        *'"state": "pending"'*'"reason": "no-record"'*) return 0 ;;
    esac
    return 1
}

# This boot's startup must be ready (`--boot-state` 0) AND `--pm-ready` must pass (0). Refuse anything else.
# A transient in-progress startup (journal still running, or not yet written) is
# retried every 2s, sharing the remaining WAIT_MAX_S budget via `waited`, re-checking
# BOOT_OFF/M2_FLAG each round. Terminal failures never retry.
v2_gate() {
    if [ "$V2_MODE" = "refuse" ]; then
        log "v2 gate: unusable gate path $V2_GATE; skipping M2 re-arm"
        return 1
    fi
    if [ "$V2_MODE" != "v2" ]; then
        log "v2 gate: no v2 startup gate configured; proceeding"
        return 0
    fi
    local rc out waiting=0
    while :; do
        if [ -e "$BOOT_OFF" ]; then
            log "phxboot-off appeared during v2 gate wait: skipping M2 re-arm"
            return 1
        fi
        if [ ! -e "$M2_FLAG" ]; then
            log "opt-in $M2_FLAG disappeared during v2 gate wait: leaving single-shot M2 semantics"
            return 1
        fi
        out="$("$V2_PYTHON" -B "$V2_TOOL" --config "$V2_CONFIG" --boot-state 2>&1)"; rc=$?
        if [ "$rc" -eq 0 ]; then
            break
        fi
        if ! v2_boot_state_transient "$rc" "$out"; then
            log "v2 gate: this boot's startup is not ready (boot-state rc=$rc): $out; skipping M2 re-arm"
            return 1
        fi
        if [ "$waited" -ge "$WAIT_MAX_S" ]; then
            log "v2 gate: boot startup still in progress (rc=$rc) after ${waited}s; WAIT_MAX_S=${WAIT_MAX_S}s exceeded; skipping M2 re-arm: $out"
            return 1
        fi
        if [ "$waiting" -eq 0 ]; then
            log "v2 gate: boot startup still in progress (rc=$rc); waiting up to ${WAIT_MAX_S}s (already waited ${waited}s)"
            waiting=1
        fi
        sleep 2
        waited=$((waited + 2))
    done
    log "v2 gate: boot-state ready after ${waited}s: $out"
    out="$("$V2_PYTHON" -B "$V2_TOOL" --config "$V2_CONFIG" --pm-ready 2>&1)"; rc=$?
    if [ "$rc" -ne 0 ]; then
        log "v2 gate: --pm-ready rc=$rc: $out; skipping M2 re-arm"
        return 1
    fi
    log "v2 gate: pm-ready: $out"
    return 0
}

# Ensure the log is readable without root.
touch "$LOG" 2>/dev/null && chmod 0644 "$LOG" 2>/dev/null || true

log "start (pid=$$ dry_run=$DRY_RUN gate=$V2_GATE)"

# ---- safe early exits: never write phxfb-boot from any of these ----
if [ "$(sget kern.safeboot)" = "1" ]; then
    log "safe boot: skipping M2 re-arm"
    exit 0
fi

bootargs="$("$SYSCTL_BIN" -n kern.bootargs 2>/dev/null || "$NVRAM_BIN" boot-args 2>/dev/null || true)"
case "$bootargs" in
    *-phxfboff*)
        log "-phxfboff present: skipping M2 re-arm"
        exit 0
        ;;
esac

if [ -e "$BOOT_OFF" ]; then
    log "phxboot-off present: skipping M2 re-arm"
    exit 0
fi

if [ ! -e "$M2_FLAG" ]; then
    log "opt-in $M2_FLAG absent: leaving single-shot M2 semantics"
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
    log "WARN: unusable v2 gate path $V2_GATE: M2 re-arm will be skipped"
fi

# ---- wait until this boot is fully up on M2 (and zero-copy is settled) ----
waited=0
ready=0
while [ "$waited" -lt "$WAIT_MAX_S" ]; do
    if [ -e "$BOOT_OFF" ]; then
        log "phxboot-off appeared during wait: skipping M2 re-arm"
        exit 0
    fi
    if [ ! -e "$M2_FLAG" ]; then
        log "opt-in $M2_FLAG disappeared during wait: leaving single-shot M2 semantics"
        exit 0
    fi

    iop_ok="$(sget debug.nvaccel_iop_ok)"
    surf="$(sget debug.phx_surfshare)"
    flip="$(sget debug.nvaccel_iop_flip)"
    zc="$(sget debug.phxfb_zerocopy)"

    # When zero-copy is enabled (not opted out and the sysctl exists), wait for
    # phx-zerocopy.sh to have enabled AND stabilized it (1/1/1) before re-arming.
    zc_ok=1
    if [ ! -e "$ZC_OFF" ] && [ -n "$zc" ]; then
        if [ "$zc" = "1" ] && [ "$surf" = "1" ] && [ "$flip" = "1" ]; then
            zc_ok=1
        else
            zc_ok=0
        fi
    fi

    if [ ! -e "$PHXBOOT_MARK" ] && [ ! -e "$ZC_MARK" ] \
        && "$PGREP_BIN" -qx WindowServer 2>/dev/null \
        && "$IOREG_BIN" -rc PhxAMDFB -d0 2>/dev/null | grep -q PhxAMDFB \
        && "$IOREG_BIN" -rc NMXAccel -d0 2>/dev/null | grep -q NMXAccel \
        && is_int "$iop_ok" && [ "$iop_ok" -gt 0 ] \
        && [ "$zc_ok" = 1 ]; then
        ready=1
        break
    fi
    sleep 2
    waited=$((waited + 2))
done

if [ "$ready" != 1 ]; then
    log "INFO: M2 not active/ready after ${waited}s; skipping re-arm (leaving phxfb-boot unset)"
    exit 0
fi

if [ -e "$BOOT_OFF" ]; then
    log "phxboot-off appeared during wait: skipping M2 re-arm"
    exit 0
fi
if [ ! -e "$M2_FLAG" ]; then
    log "opt-in $M2_FLAG disappeared during wait: leaving single-shot M2 semantics"
    exit 0
fi

log "M2 ready after ${waited}s: iop_ok=$iop_ok zc=$zc surfshare=$surf iop_flip=$flip"

# ---- gate on this boot's v2 startup (only when a gate path is present) ----
if v2_gate_present; then
    if ! v2_gate; then
        log "v2 gate skipped M2 re-arm"
        exit 0
    fi
fi

# ---- stabilization window: only arm a boot that stays healthy ----
ws_before="$("$PGREP_BIN" -x WindowServer 2>/dev/null | head -n1 || true)"; ws_before="${ws_before:-0}"
ips_before="$(count_ws_reports)"; ips_before="${ips_before:-0}"
zc_before="$(sget debug.phxfb_zc_faults)"; zc_before="${zc_before:-0}"
hang_before="$(sget debug.phx_hang_kills)"; hang_before="${hang_before:-0}"
uma_before="$(sget debug.phx_uma_vram_faults)"; uma_before="${uma_before:-0}"

if [ "$zc_before" != "0" ] || [ "$hang_before" != "0" ] || [ "$uma_before" != "0" ]; then
    log "WARN: skipping M2 re-arm due to non-zero pre-existing faults (zc=$zc_before hang=$hang_before uma=$uma_before)"
    exit 0
fi

log "stabilizing ${STABLE_S}s: ws=$ws_before wsreports=$ips_before zc_faults=$zc_before hang=$hang_before uma=$uma_before"

remaining="$STABLE_S"
while [ "$remaining" -gt 0 ]; do
    step=5
    [ "$remaining" -lt 5 ] && step="$remaining"
    sleep "$step"
    remaining=$((remaining - step))
    if [ -e "$BOOT_OFF" ]; then
        log "phxboot-off appeared during stabilization: skipping M2 re-arm"
        exit 0
    fi
    if [ ! -e "$M2_FLAG" ]; then
        log "opt-in $M2_FLAG disappeared during stabilization: leaving single-shot M2 semantics"
        exit 0
    fi
done

ws_after="$("$PGREP_BIN" -x WindowServer 2>/dev/null | head -n1 || true)"; ws_after="${ws_after:-0}"
ips_after="$(count_ws_reports)"; ips_after="${ips_after:-0}"
zc_after="$(sget debug.phxfb_zc_faults)"; zc_after="${zc_after:-0}"
hang_after="$(sget debug.phx_hang_kills)"; hang_after="${hang_after:-0}"
uma_after="$(sget debug.phx_uma_vram_faults)"; uma_after="${uma_after:-0}"

trip=""
[ "$ws_after" != "$ws_before" ] && trip="$trip ws=$ws_before->$ws_after"
if is_int "$ips_after" && is_int "$ips_before" && [ "$ips_after" -gt "$ips_before" ]; then
    trip="$trip wsreports=$ips_before->$ips_after"
fi
[ "$zc_after" != "0" ] && trip="$trip zc_faults=$zc_after"
if is_int "$hang_after" && is_int "$hang_before" && [ "$hang_after" -gt "$hang_before" ]; then
    trip="$trip hang=$hang_before->$hang_after"
fi
if is_int "$uma_after" && is_int "$uma_before" && [ "$uma_after" -gt "$uma_before" ]; then
    trip="$trip uma=$uma_before->$uma_after"
fi

# Re-verify the M2 desktop is still the one we are about to re-arm.
"$PGREP_BIN" -qx WindowServer 2>/dev/null || trip="$trip windowserver=gone"
"$IOREG_BIN" -rc PhxAMDFB -d0 2>/dev/null | grep -q PhxAMDFB || trip="$trip phxamdfb=gone"
"$IOREG_BIN" -rc NMXAccel -d0 2>/dev/null | grep -q NMXAccel || trip="$trip nmxaccel=gone"

if [ -n "$trip" ]; then
    log "ERROR: stabilization guard failed before M2 re-arm ($trip)"
    exit 1
fi

# ---- arm NVRAM: only now, on a verified stable M2 boot ----
if [ "$DRY_RUN" = "1" ]; then
    log "DRY_RUN: nvram phxfb-boot=1 && IONVRAM-FORCESYNCNOW-PROPERTY=phxfb"
    exit 0
fi

"$NVRAM_BIN" phxfb-boot=1 || log "WARN: nvram phxfb-boot=1 returned non-zero"
"$NVRAM_BIN" IONVRAM-FORCESYNCNOW-PROPERTY=phxfb || log "WARN: IONVRAM-FORCESYNCNOW-PROPERTY=phxfb returned non-zero"
sync

readback="$("$NVRAM_BIN" phxfb-boot 2>/dev/null || true)"
if printf '%s' "$readback" | grep -q '1'; then
    log "M2 REARM OK: phxfb-boot=1 committed (iop_ok=$(sget debug.nvaccel_iop_ok) zc=$(sget debug.phxfb_zerocopy) zc_flips=$(sget debug.phxfb_zc_flips))"
    exit 0
fi

log "ERROR: readback did not confirm phxfb-boot=1: $readback"
exit 1
