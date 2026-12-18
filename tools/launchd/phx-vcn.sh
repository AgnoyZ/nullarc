#!/bin/bash
# Standalone boot-time VCN 4.0.2 VideoToolbox bring-up for nullarc on Phoenix / Hawk Point (Radeon 780M).
# Stages official linux-firmware vcn_4_0_2.bin into the PSP TMR via selector 125 and enables debug.phx_vcn_vt=1.
# Never modifies EFI, kexts, NVRAM, SIP, or NVMTLDriver.bundle.
#
# Kill switch: touch /Users/Shared/gpu/phxvcn-off
# Arena fallback switch: touch /Users/Shared/gpu/phxvcn-arena-bar0 (forces the legacy 58 MiB BAR0 arena)
# Crash-loop marker: /var/db/phxvcn.pending (fail closed if a prior boot crashed mid-stage)
# PHX_VCN_DRY_RUN=1 logs actions without mutating hardware; PHX_VCN_* override paths for tests.
set -u

KILL_SWITCH="${PHX_VCN_OFF:-/Users/Shared/gpu/phxvcn-off}"
ARENA_BAR0_SWITCH="${PHX_VCN_ARENA_BAR0_SWITCH:-/Users/Shared/gpu/phxvcn-arena-bar0}"
ARENA_SOURCE="${PHX_VCN_ARENA_SOURCE:-1}"
# Dynamic per-BO VCN GPUVM gate (debug.phx_vcn_gpuvm): DEFAULT 0 (Stage 1/2). An explicit
# PHX_VCN_GPUVMB=1 opts in once Stage 3 is approved; the kill-switch always forces 0.
GPUVMB_SWITCH="${PHX_VCN_GPUVMB_SWITCH:-/Users/Shared/gpu/phxvcn-gpuvm-off}"
GPUVMB_ENABLE="${PHX_VCN_GPUVMB:-0}"
VCN_MARK="${PHX_VCN_MARK:-/var/db/phxvcn.pending}"
PHXBOOT_MARK="${PHX_VCN_PHXBOOT_MARK:-/var/db/phxboot.pending}"
LOG="${PHX_VCN_LOG:-/var/log/phx-vcn.log}"
STAGE_BIN="${PHX_VCN_STAGE_BIN:-/Library/Application Support/Nullarc/phx-vcnstage}"
FW_PATH="${PHX_VCN_FW_PATH:-/Library/Application Support/Nullarc/vcn_4_0_2.bin}"
FW_WANT_SHA="5633a5212d41e1f3932c1e7e630b1f2c8c4d27bc53ce8149c3be75d1d832053c"
WAIT_MAX_S="${PHX_VCN_WAIT_MAX:-180}"
GUARD_S="${PHX_VCN_GUARD_S:-2}"
DRY_RUN="${PHX_VCN_DRY_RUN:-0}"
V2_GATE="${PHX_VCN_V2_GATE:-/Users/Shared/phx-v2/startup/pm-gate.conf}"
V2_PYTHON="${PHX_VCN_V2_PYTHON:-/usr/bin/python3}"
V2_TOOL=""
V2_CONFIG=""
V2_MODE="legacy"

log() {
    local ts
    ts="$(date '+%F %T')"
    printf '%s [phx-vcn] %s\n' "$ts" "$*" >>"$LOG" 2>/dev/null || true
    printf '%s [phx-vcn] %s\n' "$ts" "$*"
}

sget() {
    /usr/sbin/sysctl -n "$1" 2>/dev/null || echo ""
}

sset() {
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY_RUN: sysctl -w $1=$2"
        return 0
    fi
    /usr/sbin/sysctl -w "$1=$2" >/dev/null 2>&1
}

v2_gate_present() {
    [ -e "$V2_GATE" ] || [ -L "$V2_GATE" ]
}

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

v2_gate() {
    if [ "$V2_MODE" = "refuse" ]; then
        log "v2 gate: unusable gate path; skipping VCN bring-up"
        return 1
    fi
    if [ "$V2_MODE" != "v2" ]; then
        log "v2 gate: no v2 startup gate configured; legacy state==1 gate"
        return 0
    fi
    local waited=0 rc=2 out=""
    while :; do
        if [ -e "$KILL_SWITCH" ]; then
            log "kill switch appeared during v2 gate: exiting"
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
        log "v2 gate: boot-state not ready (rc=$rc): $out; skipping VCN bring-up"
        return 1
    fi
    log "v2 gate: boot-state ready: $out"
    out="$("$V2_PYTHON" -B "$V2_TOOL" --config "$V2_CONFIG" --pm-ready 2>&1)"; rc=$?
    if [ "$rc" -ne 0 ]; then
        log "v2 gate: --pm-ready rc=$rc: $out; skipping VCN bring-up"
        return 1
    fi
    log "v2 gate: pm-ready: $out"
    return 0
}

touch "$LOG" 2>/dev/null || true
chmod 0644 "$LOG" 2>/dev/null || true

log "start (dry_run=$DRY_RUN)"

# 1. Independent kill switch
if [ -e "$KILL_SWITCH" ]; then
    log "kill switch present ($KILL_SWITCH): skipping VCN bring-up"
    exit 0
fi

# 2. Fail-closed crash-loop guard
if [ -e "$VCN_MARK" ]; then
    log "ERROR: prior incomplete VCN marker ($VCN_MARK) detected; failing closed (remove marker after inspecting)"
    exit 0
fi

if v2_gate_present; then
    if ! load_v2_gate; then
        V2_MODE="refuse"
    fi
fi

# 3. Wait for phxboot.pending to clear and WindowServer + PhxBringup to be up
waited=0
while :; do
    if [ -e "$KILL_SWITCH" ]; then
        log "kill switch appeared during wait: exiting"
        exit 0
    fi
    if [ ! -e "$PHXBOOT_MARK" ] && /usr/bin/pgrep -x WindowServer >/dev/null 2>&1 && [ -n "$(sget debug.phx_vcn_vt)" ]; then
        break
    fi
    if [ "$waited" -ge "$WAIT_MAX_S" ]; then
        log "WARN: timed out after ${waited}s waiting for desktop/PhxBringup; skipping VCN bring-up"
        exit 0
    fi
    sleep 2
    waited=$((waited + 2))
done

# 4. Require Stage 11B+ kernel (debug.phx_vcn_powerdown_mode OID proves dpgStop fix is present)
if [ -z "$(sget debug.phx_vcn_powerdown_mode)" ]; then
    log "WARN: debug.phx_vcn_powerdown_mode absent (older PhxBringup without dpgStop fix); refusing VCN enable"
    exit 0
fi

if ! v2_gate; then
    exit 0
fi

# 5. Pre-flight fault check
ws_before="$(/usr/bin/pgrep -x WindowServer | head -n1 || echo 0)"
hang_before="$(sget debug.phx_hang_kills)"; hang_before="${hang_before:-0}"
uma_before="$(sget debug.phx_uma_vram_faults)"; uma_before="${uma_before:-0}"
zc_before="$(sget debug.phxfb_zc_faults)"; zc_before="${zc_before:-0}"
verr_before="$(sget debug.phx_vcn_errors)"; verr_before="${verr_before:-0}"
vrst_before="$(sget debug.phx_vcn_resets)"; vrst_before="${vrst_before:-0}"

if [ "$hang_before" != "0" ] || [ "$uma_before" != "0" ] || [ "$zc_before" != "0" ] || [ "$verr_before" != "0" ] || [ "$vrst_before" != "0" ]; then
    log "WARN: skipping VCN bring-up due to non-zero pre-existing faults (hang=$hang_before uma=$uma_before zc=$zc_before vcn_err=$verr_before vcn_rst=$vrst_before)"
    exit 0
fi

# 6. Verify staging binary and firmware SHA-256
if [ ! -x "$STAGE_BIN" ]; then
    log "ERROR: staging tool missing or not executable: $STAGE_BIN"
    exit 1
fi
if [ ! -f "$FW_PATH" ]; then
    log "ERROR: VCN firmware missing: $FW_PATH"
    exit 1
fi
got_sha="$(/usr/bin/shasum -a 256 "$FW_PATH" | /usr/bin/awk '{print $1}')"
if [ "$got_sha" != "$FW_WANT_SHA" ]; then
    log "ERROR: VCN firmware SHA-256 mismatch ($got_sha != $FW_WANT_SHA); refusing"
    exit 1
fi

# 6b. Select the coherent arena source BEFORE firmware staging, because loading the VCN firmware
# initializes the one-shot coherent pool (debug.phx_vcn_arena_source=1 -> 128 MiB high-UMA, with
# kernel fallback to 64 MiB UMA then the 58 MiB BAR0 carve-out; 0 -> legacy 58 MiB BAR0 only).
case "$ARENA_SOURCE" in
    0|1) ;;
    *)
        log "WARN: invalid PHX_VCN_ARENA_SOURCE=$ARENA_SOURCE (expected 0 or 1); using legacy 0"
        ARENA_SOURCE=0
        ;;
esac
if [ -e "$ARENA_BAR0_SWITCH" ]; then
    log "arena BAR0 fallback switch present ($ARENA_BAR0_SWITCH): using legacy 58 MiB BAR0"
    ARENA_SOURCE=0
fi
arena_src_cur="$(sget debug.phx_vcn_arena_source)"
if [ -z "$arena_src_cur" ]; then
    log "WARN: debug.phx_vcn_arena_source absent (older PhxBringup); keeping kernel default (58 MiB BAR0)"
else
    if [ "$arena_src_cur" != "$ARENA_SOURCE" ]; then
        if sset debug.phx_vcn_arena_source "$ARENA_SOURCE"; then
            log "arena source requested: $ARENA_SOURCE (was $arena_src_cur)"
        else
            log "WARN: failed setting debug.phx_vcn_arena_source=$ARENA_SOURCE (keeping $arena_src_cur)"
        fi
    else
        log "arena source already: $ARENA_SOURCE"
    fi
fi

# 6c. Select the dynamic VCN GPUVM gate BEFORE staging. Baseline default is 0 (fail-closed): dynamic
# BOs are only for an explicitly authorized Stage 3 trial via PHX_VCN_GPUVMB=1, and the kill-switch forces 0.
case "$GPUVMB_ENABLE" in
    0|1) ;;
    *)
        log "WARN: invalid PHX_VCN_GPUVMB=$GPUVMB_ENABLE (expected 0 or 1); using 0"
        GPUVMB_ENABLE=0
        ;;
esac
if [ -e "$GPUVMB_SWITCH" ]; then
    log "VCN GPUVM kill switch present ($GPUVMB_SWITCH): forcing debug.phx_vcn_gpuvm=0"
    GPUVMB_ENABLE=0
fi
gpuvm_cur="$(sget debug.phx_vcn_gpuvm)"
if [ -z "$gpuvm_cur" ]; then
    log "debug.phx_vcn_gpuvm absent (older PhxBringup); dynamic VCN GPUVM unavailable (fail-closed)"
else
    if [ "$gpuvm_cur" != "$GPUVMB_ENABLE" ]; then
        if sset debug.phx_vcn_gpuvm "$GPUVMB_ENABLE"; then
            log "VCN GPUVM gate requested: $GPUVMB_ENABLE (was $gpuvm_cur)"
        else
            log "WARN: failed setting debug.phx_vcn_gpuvm=$GPUVMB_ENABLE (keeping $gpuvm_cur)"
        fi
    else
        log "VCN GPUVM gate already: $GPUVMB_ENABLE"
    fi
fi

# 7. Write pending marker, stage firmware (idempotent), enable gate
if [ "$DRY_RUN" != "1" ]; then
    printf '%s\n' "$(/usr/sbin/sysctl -n kern.bootsessionuuid 2>/dev/null || echo unknown)" >"$VCN_MARK"
    /bin/sync
fi

fw_loaded="$(/usr/sbin/ioreg -r -c PhxBringup -d 1 2>/dev/null | /usr/bin/awk -F'= ' '/"phx-vcn-fw-loaded"/{print $2; exit}')"
if [ "$fw_loaded" = "Yes" ]; then
    log "VCN firmware already loaded (phx-vcn-fw-loaded=Yes); skipping re-stage"
    if [ "$ARENA_SOURCE" = "1" ] && [ "$DRY_RUN" != "1" ]; then
        early_backing="$(/usr/sbin/ioreg -r -c PhxBringup -d 1 2>/dev/null | /usr/bin/awk -F'= ' '/"phx-vcn-arena-backing"/{print $2; exit}')"
        case "${early_backing:-}" in
            uma-*) ;;
            *) log "WARN: arena pool was already initialized (backing=${early_backing:-unknown}, pool=$(/usr/sbin/ioreg -r -c PhxBringup -d 1 2>/dev/null | /usr/bin/awk -F'= ' '/"phx-vcn-arena-pool-bytes"/{print $2; exit}')); arena source change takes effect on next boot/teardown" ;;
        esac
    fi
else
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY_RUN: $STAGE_BIN stage $FW_PATH"
    else
        stage_out="$("$STAGE_BIN" stage "$FW_PATH" 2>&1)"; stage_rc=$?
        log "stage rc=$stage_rc: $(printf '%s' "$stage_out" | tr '\n' ' ')"
        if [ "$stage_rc" -ne 0 ]; then
            log "ERROR: firmware staging failed (rc=$stage_rc); leaving gate off"
            sset debug.phx_vcn_vt 0 || true
            rm -f "$VCN_MARK"
            exit 1
        fi
    fi
fi

sset debug.phx_vcn_vt 1 || {
    log "ERROR: failed setting debug.phx_vcn_vt=1"
    [ "$DRY_RUN" = "1" ] || rm -f "$VCN_MARK"
    exit 1
}

# 8. Post-apply health guard
sleep "$GUARD_S"
ws_after="$(/usr/bin/pgrep -x WindowServer | head -n1 || echo 0)"
hang_after="$(sget debug.phx_hang_kills)"; hang_after="${hang_after:-0}"
uma_after="$(sget debug.phx_uma_vram_faults)"; uma_after="${uma_after:-0}"
zc_after="$(sget debug.phxfb_zc_faults)"; zc_after="${zc_after:-0}"
verr_after="$(sget debug.phx_vcn_errors)"; verr_after="${verr_after:-0}"
vrst_after="$(sget debug.phx_vcn_resets)"; vrst_after="${vrst_after:-0}"

if [ "$ws_after" != "$ws_before" ] || [ "$hang_after" -gt "$hang_before" ] || [ "$uma_after" -gt "$uma_before" ] || [ "$zc_after" -gt "$zc_before" ] || [ "$verr_after" -gt "$verr_before" ] || [ "$vrst_after" -gt "$vrst_before" ]; then
    log "ERROR: VCN health guard tripped (ws $ws_before->$ws_after hang $hang_before->$hang_after uma $uma_before->$uma_after zc $zc_before->$zc_after verr $verr_before->$verr_after vrst $vrst_before->$vrst_after); reverting debug.phx_vcn_vt=0"
    sset debug.phx_vcn_vt 0 || true
    [ "$DRY_RUN" = "1" ] || rm -f "$VCN_MARK"
    exit 1
fi

if [ "$DRY_RUN" != "1" ]; then
    rm -f "$VCN_MARK"
    /bin/sync
fi

backing="$(/usr/sbin/ioreg -r -c PhxBringup -d 1 2>/dev/null | /usr/bin/awk -F'= ' '/"phx-vcn-arena-backing"/{print $2; exit}')"
pool="$(/usr/sbin/ioreg -r -c PhxBringup -d 1 2>/dev/null | /usr/bin/awk -F'= ' '/"phx-vcn-arena-pool-bytes"/{print $2; exit}')"
if [ "$ARENA_SOURCE" = "1" ] && [ "$DRY_RUN" != "1" ]; then
    case "${backing:-}" in
        uma-*)
            if [ "${pool:-0}" != "134217728" ]; then
                log "WARN: high-UMA arena degraded to ${pool:-0} bytes (backing=${backing}); 128 MiB slice unavailable"
            fi
            ;;
        *)
            log "WARN: high-UMA arena unavailable; kernel fell back to ${backing:-unknown} pool=${pool:-0} (graceful 58 MiB BAR0)"
            ;;
    esac
fi
log "VCN OK: gate=$(sget debug.phx_vcn_vt) powerdown_mode=$(sget debug.phx_vcn_powerdown_mode) fw_loaded=$(/usr/sbin/ioreg -r -c PhxBringup -d 1 2>/dev/null | /usr/bin/awk -F'= ' '/"phx-vcn-fw-loaded"/{print $2; exit}') arena_source=$(sget debug.phx_vcn_arena_source) gpuvm=$(sget debug.phx_vcn_gpuvm) backing=${backing:-unknown} pool=${pool:-0} ws=$ws_after"
exit 0
