#!/bin/bash
# nullarc boot guard: post-upgrade WindowServer / PhxAccel health gate + crash-loop detector.
#
# Waits for WindowServer, verifies that the SAME WindowServer PID stays alive
# for a stabilization window (default 45 s) with zero new WindowServer*.ips
# reports since boot and healthy Phx fault counters (and PhxAccel loaded when
# the guard is armed).  On healthy steady state it writes boot-ok (current boot
# UUID) and resets fail-count to 0.  On a crash loop it increments fail-count,
# writes lastgood-trigger, arms the global kill switch and (only at the login
# window, at most once per boot) requests one bounded reboot.
# Never writes EFI/NVRAM/SIP and never calls launchctl bootout.
# All paths/binaries are overridable through PHX_BOOTGUARD_* for offline tests.
set -u

STATE_DIR="${PHX_BOOTGUARD_STATE_DIR:-/private/var/db/nullarc-installer}"
BOOT_OK="${PHX_BOOTGUARD_BOOT_OK:-$STATE_DIR/boot-ok}"
FAIL_COUNT="${PHX_BOOTGUARD_FAIL_COUNT:-$STATE_DIR/fail-count}"
TRIGGER="${PHX_BOOTGUARD_TRIGGER:-$STATE_DIR/lastgood-trigger}"
ARMED_MARKER="${PHX_BOOTGUARD_ARMED_MARKER:-$STATE_DIR/bootguard.armed}"
REBOOT_MARKER="${PHX_BOOTGUARD_REBOOT_MARKER:-$STATE_DIR/bootguard-rebooted}"
KILL_SWITCH="${PHX_BOOTGUARD_KILL_SWITCH:-/Users/Shared/gpu/phx-off}"
DR="${PHX_BOOTGUARD_DR:-/Library/Logs/DiagnosticReports}"
LOG="${PHX_BOOTGUARD_LOG:-/var/log/phx-bootguard.log}"
STABLE_S="${PHX_BOOTGUARD_STABLE_S:-45}"
POLL_S="${PHX_BOOTGUARD_POLL_S:-5}"
WAIT_S="${PHX_BOOTGUARD_WAIT_S:-180}"
DRY_RUN="${PHX_BOOTGUARD_DRY_RUN:-0}"
SYSCTL_BIN="${PHX_BOOTGUARD_SYSCTL_BIN:-/usr/sbin/sysctl}"
PGREP_BIN="${PHX_BOOTGUARD_PGREP_BIN:-/usr/bin/pgrep}"
KMUTIL_BIN="${PHX_BOOTGUARD_KMUTIL_BIN:-/usr/bin/kmutil}"
KEXTSTAT_BIN="${PHX_BOOTGUARD_KEXTSTAT_BIN:-/usr/sbin/kextstat}"
SHUTDOWN_BIN="${PHX_BOOTGUARD_SHUTDOWN_BIN:-/sbin/shutdown}"
STAT_BIN="${PHX_BOOTGUARD_STAT_BIN:-/usr/bin/stat}"
CONSOLE_OWNER="${PHX_BOOTGUARD_CONSOLE_OWNER:-}"
BOOT_UUID_ENV="${PHX_BOOTGUARD_BOOT_UUID:-}"
SLEEP_BIN="${PHX_BOOTGUARD_SLEEP_BIN:-sleep}"

log() {
    local ts
    ts="$(date '+%F %T')"
    printf '%s [phx-bootguard] %s\n' "$ts" "$*" >>"$LOG" 2>/dev/null || true
    printf '%s [phx-bootguard] %s\n' "$ts" "$*"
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
    "$SYSCTL_BIN" -n "$1" 2>/dev/null | tr -d '\r\n' || true
}

boot_uuid() {
    if [ -n "$BOOT_UUID_ENV" ]; then
        printf '%s\n' "$BOOT_UUID_ENV"
        return 0
    fi
    local value
    value="$("$SYSCTL_BIN" -n kern.bootsessionuuid 2>/dev/null | head -n 1 | tr -d '[:space:]')"
    printf '%s\n' "$value"
}

boot_epoch() {
    local raw
    raw="$("$SYSCTL_BIN" -n kern.boottime 2>/dev/null || true)"
    local sec
    sec="$(printf '%s\n' "$raw" | sed -n 's/.*sec = \([0-9][0-9]*\).*/\1/p' | head -n 1)"
    if is_int "${sec:-}"; then
        printf '%s\n' "$sec"
    else
        printf '0\n'
    fi
}

windowserver_pid() {
    local value
    value="$("$PGREP_BIN" -x WindowServer 2>/dev/null | sort -n | head -n 1 | tr -d '[:space:]')"
    if is_int "${value:-}" && [ "${value:-0}" -gt 0 ]; then
        printf '%s\n' "$value"
    else
        printf '\n'
    fi
}

count_new_ws_reports() {
    local boot_epoch=$1 count=0 f mtime
    [ -d "$DR" ] || { printf '0\n'; return 0; }
    for f in "$DR"/WindowServer*.ips; do
        [ -f "$f" ] || continue
        mtime="$("$STAT_BIN" -f %m "$f" 2>/dev/null || echo 0)"
        case "$mtime" in ''|*[!0-9]*) mtime=0 ;; esac
        if [ "$mtime" -ge "$boot_epoch" ]; then
            count=$((count + 1))
        fi
    done
    printf '%s\n' "$count"
}

phxaccel_loaded() {
    if [ -x "$KMUTIL_BIN" ] && "$KMUTIL_BIN" showloaded --list-only 2>/dev/null | grep -q 'com.luuumi.PhxAccel'; then
        return 0
    fi
    if [ -x "$KEXTSTAT_BIN" ] && "$KEXTSTAT_BIN" 2>/dev/null | grep -q 'com.luuumi.PhxAccel'; then
        return 0
    fi
    return 1
}

ensure_state_dir() {
    [ "$DRY_RUN" = "1" ] && return 0
    mkdir -p "$STATE_DIR" 2>/dev/null || true
}

write_state() {
    local path=$1 value=$2
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY_RUN: write $path <- $value"
        return 0
    fi
    ensure_state_dir
    printf '%s\n' "$value" >"$path" 2>/dev/null || log "WARN: cannot write $path"
    chmod 600 "$path" 2>/dev/null || true
}

set_kill_switch() {
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY_RUN: arm kill switch $KILL_SWITCH"
        return 0
    fi
    mkdir -p "$(dirname "$KILL_SWITCH")" 2>/dev/null || true
    : >"$KILL_SWITCH" 2>/dev/null || log "WARN: cannot arm kill switch $KILL_SWITCH"
}

maybe_reboot() {
    local owner prev
    owner="$CONSOLE_OWNER"
    if [ -z "$owner" ]; then
        owner="$("$STAT_BIN" -f %Su /dev/console 2>/dev/null || echo unknown)"
    fi
    if [ "$owner" != "root" ]; then
        log "crash loop at console owner=$owner (not login window): no automatic reboot"
        return 0
    fi
    prev=""
    if [ -f "$REBOOT_MARKER" ]; then
        prev="$(tr -d '[:space:]' <"$REBOOT_MARKER" 2>/dev/null || true)"
    fi
    if [ "$prev" = "$BOOT_UUID" ]; then
        log "already requested the single bounded reboot for boot $BOOT_UUID; not looping"
        return 0
    fi
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY_RUN: $SHUTDOWN_BIN -r now"
        return 0
    fi
    write_state "$REBOOT_MARKER" "$BOOT_UUID"
    log "triggering single bounded reboot: $SHUTDOWN_BIN -r now"
    "$SHUTDOWN_BIN" -r now >/dev/null 2>&1 || log "WARN: shutdown command failed"
    return 0
}

BOOT_UUID="$(boot_uuid)"
BOOT_EPOCH="$(boot_epoch)"
log "start (boot_uuid=${BOOT_UUID:-unknown}, stable=${STABLE_S}s, dry_run=$DRY_RUN)"

# 1. Wait for WindowServer to appear.
START_EPOCH="$(date +%s)"
PID=""
while :; do
    PID="$(windowserver_pid)"
    [ -n "$PID" ] && break
    NOW="$(date +%s)"
    ELAPSED=$((NOW - START_EPOCH))
    if [ "$ELAPSED" -ge "$WAIT_S" ]; then
        break
    fi
    "$SLEEP_BIN" "$POLL_S" >/dev/null 2>&1 || true
done

UNHEALTHY=0
CRASH_LOOP=0
REASONS=""
add_reason() {
    if [ -z "$REASONS" ]; then
        REASONS="$1"
    else
        REASONS="$REASONS; $1"
    fi
}

SEEN_PIDS=""
PID_COUNT=0
if [ -z "$PID" ]; then
    add_reason "WindowServer not running after ${WAIT_S}s"
    UNHEALTHY=1
    CRASH_LOOP=1
else
    SEEN_PIDS=" $PID "
    PID_COUNT=1
    STABLE_START="$(date +%s)"
    while :; do
        NOW="$(date +%s)"
        if [ $((NOW - STABLE_START)) -ge "$STABLE_S" ]; then
            break
        fi
        "$SLEEP_BIN" "$POLL_S" >/dev/null 2>&1 || true
        NEWPID="$(windowserver_pid)"
        if [ -z "$NEWPID" ]; then
            add_reason "WindowServer disappeared during stability window"
            PID=""
            break
        fi
        case "$SEEN_PIDS" in
            *" $NEWPID "*) ;;
            *)
                SEEN_PIDS="$SEEN_PIDS$NEWPID "
                PID_COUNT=$((PID_COUNT + 1))
                if [ "$PID_COUNT" -ge 4 ]; then
                    add_reason "WindowServer PID churn ($PID_COUNT distinct PIDs)"
                    CRASH_LOOP=1
                    UNHEALTHY=1
                    break
                fi
                ;;
        esac
        if [ "$NEWPID" != "$PID" ]; then
            log "WindowServer PID changed: $PID -> $NEWPID"
            PID="$NEWPID"
            STABLE_START="$(date +%s)"
        fi
    done
fi

if [ "$PID_COUNT" -ge 4 ]; then
    add_reason "WindowServer PID churn ($PID_COUNT distinct PIDs)"
    CRASH_LOOP=1
    UNHEALTHY=1
fi

NEW_IPS="$(count_new_ws_reports "$BOOT_EPOCH")"
if [ "${NEW_IPS:-0}" -gt 0 ]; then
    add_reason "WindowServer crash reports since boot: $NEW_IPS"
    UNHEALTHY=1
fi
if [ "${NEW_IPS:-0}" -ge 3 ]; then
    CRASH_LOOP=1
fi

for key in debug.phx_hang_kills debug.phx_soft_resets debug.phx_uma_vram_faults \
           debug.phxfb_zc_faults debug.phx_pm_errors; do
    value="$(sget "$key")"
    if is_int "${value:-}" && [ "$value" != "0" ]; then
        add_reason "$key=$value"
        UNHEALTHY=1
    fi
done

if [ -e "$ARMED_MARKER" ]; then
    if ! phxaccel_loaded; then
        add_reason "PhxAccel not loaded while bootguard is armed"
        UNHEALTHY=1
    fi
fi

if [ "$UNHEALTHY" = "0" ]; then
    write_state "$BOOT_OK" "$BOOT_UUID"
    write_state "$FAIL_COUNT" "0"
    if [ "$DRY_RUN" != "1" ]; then
        rm -f "$TRIGGER" 2>/dev/null || true
    else
        log "DRY_RUN: remove $TRIGGER"
    fi
    log "boot healthy: boot-ok recorded (WindowServer pid=$PID, new_reports=$NEW_IPS)"
    exit 0
fi

BEFORE="$(cat "$FAIL_COUNT" 2>/dev/null | tr -d '[:space:]' || true)"
is_int "${BEFORE:-}" || BEFORE=0
AFTER=$((BEFORE + 1))
write_state "$FAIL_COUNT" "$AFTER"
if [ "$CRASH_LOOP" = "1" ]; then
    write_state "$TRIGGER" "${BOOT_UUID:-unknown}:${REASONS}"
fi
set_kill_switch
log "unhealthy (fail-count=$AFTER): $REASONS"
if [ "$CRASH_LOOP" = "1" ]; then
    maybe_reboot
fi
exit 0
