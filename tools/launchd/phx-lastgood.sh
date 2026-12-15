#!/bin/bash
# nullarc one-shot last-good automatic rollback daemon.
#
# Armed by `nullarc-ctl upgrade` with the previous verified root-owned backup.
# On boot:
#   * if boot-ok already matches the current boot UUID, self-clean (healthy);
#   * if fail-count >= 2 or lastgood-trigger is present and the recorded
#     root-owned backup manifest verifies, restore that backup via
#     `nullarc-ctl rollback --backup <BK>`, record lastgood-restored.json,
#     remove this daemon's plist/script from disk and request one reboot;
#   * otherwise wait briefly for bootguard to write boot-ok, then self-clean.
# It NEVER calls `launchctl bootout` on itself (the currently running daemon).
# All paths/binaries are overridable through PHX_LASTGOOD_* for offline tests.
set -u

STATE_DIR="${PHX_LASTGOOD_STATE_DIR:-/private/var/db/nullarc-installer}"
STATE_FILE="${PHX_LASTGOOD_STATE_FILE:-$STATE_DIR/lastgood.conf}"
BOOT_OK="${PHX_LASTGOOD_BOOT_OK:-$STATE_DIR/boot-ok}"
FAIL_COUNT="${PHX_LASTGOOD_FAIL_COUNT:-$STATE_DIR/fail-count}"
TRIGGER="${PHX_LASTGOOD_TRIGGER:-$STATE_DIR/lastgood-trigger}"
RESTORED_JSON="${PHX_LASTGOOD_RESTORED:-$STATE_DIR/lastgood-restored.json}"
RESTORE_INCOMPLETE="${PHX_LASTGOOD_RESTORE_INCOMPLETE:-$STATE_DIR/restore-incomplete}"
PLIST="${PHX_LASTGOOD_PLIST:-/Library/LaunchDaemons/local.nullarc.lastgood.plist}"
SCRIPT="${PHX_LASTGOOD_SCRIPT:-/Library/Application Support/NullArc/phx-lastgood.sh}"
ALT_SCRIPT="${PHX_LASTGOOD_ALT_SCRIPT:-/Library/Application Support/Nullarc/phx-lastgood.sh}"
LOG="${PHX_LASTGOOD_LOG:-/var/log/phx-lastgood.log}"
WAIT_S="${PHX_LASTGOOD_WAIT_S:-120}"
POLL_S="${PHX_LASTGOOD_POLL_S:-5}"
DRY_RUN="${PHX_LASTGOOD_DRY_RUN:-0}"
SYSCTL_BIN="${PHX_LASTGOOD_SYSCTL_BIN:-/usr/sbin/sysctl}"
SHUTDOWN_BIN="${PHX_LASTGOOD_SHUTDOWN_BIN:-/sbin/shutdown}"
STAT_BIN="${PHX_LASTGOOD_STAT_BIN:-/usr/bin/stat}"
SHASUM_BIN="${PHX_LASTGOOD_SHASUM_BIN:-/usr/bin/shasum}"
CTL="${PHX_LASTGOOD_CTL:-/Library/Application Support/NullArc/nullarc/nullarc_ctl.py}"
PYTHON_BIN="${PHX_LASTGOOD_PYTHON:-/usr/bin/python3}"
BOOT_UUID_ENV="${PHX_LASTGOOD_BOOT_UUID:-}"
ROOT_ENV="${PHX_LASTGOOD_ROOT:-}"
SLEEP_BIN="${PHX_LASTGOOD_SLEEP_BIN:-sleep}"

log() {
    local ts
    ts="$(date '+%F %T')"
    printf '%s [phx-lastgood] %s\n' "$ts" "$*" >>"$LOG" 2>/dev/null || true
    printf '%s [phx-lastgood] %s\n' "$ts" "$*"
}

is_int() {
    case "$1" in
        ''|'-') return 1 ;;
        -* ) case "${1#-}" in *[!0-9]*) return 1 ;; esac ;;
        *  ) case "$1" in *[!0-9]*) return 1 ;; esac ;;
    esac
    return 0
}

boot_uuid() {
    if [ -n "$BOOT_UUID_ENV" ]; then
        printf '%s\n' "$BOOT_UUID_ENV"
        return 0
    fi
    "$SYSCTL_BIN" -n kern.bootsessionuuid 2>/dev/null | head -n 1 | tr -d '[:space:]'
}

VERSION=""
BACKUP_DIR=""
ROOT_STATE=""
MANIFEST_SHA256=""
ARMED_UTC=""

load_state() {
    [ -f "$STATE_FILE" ] && [ ! -L "$STATE_FILE" ] || return 1
    local line key val
    while IFS= read -r line || [ -n "$line" ]; do
        [ -n "$line" ] || continue
        key="${line%%=*}"
        if [ "$key" = "$line" ]; then
            return 1
        fi
        val="${line#*=}"
        case "$key" in
            VERSION)         VERSION="$val" ;;
            BACKUP_DIR)      BACKUP_DIR="$val" ;;
            ROOT)            ROOT_STATE="$val" ;;
            MANIFEST_SHA256) MANIFEST_SHA256="$val" ;;
            ARMED_UTC)       ARMED_UTC="$val" ;;
            *) return 1 ;;
        esac
    done <"$STATE_FILE"
    [ "${VERSION:-}" = "1" ] || return 1
    case "$MANIFEST_SHA256" in
        *[!0-9a-f]*|'') return 1 ;;
    esac
    [ "${#MANIFEST_SHA256}" -eq 64 ] || return 1
    return 0
}

safe_path_chars() {
    case "$1" in
        *..*|*' '*|*"'"*|*'"'*|*'$'*|*'`'*|*';'*|*'\'*|*'|'*|*'&'*|*'<'*|*'>'*|*'('*|*')'*) return 1 ;;
    esac
    return 0
}

check_owner_and_mode() {
    local path=$1 uid mode euid other rest grp
    [ -e "$path" ] && [ ! -L "$path" ] || return 1
    uid="$("$STAT_BIN" -f %u "$path" 2>/dev/null || echo 0)"
    euid="$(id -u)"
    if [ "$euid" = "0" ]; then
        [ "$uid" = "0" ] || return 1
    else
        [ "$uid" = "$euid" ] || return 1
    fi
    mode="$("$STAT_BIN" -f %Lp "$path" 2>/dev/null || echo 777)"
    other="${mode: -1}"
    rest="${mode%?}"
    grp="${rest: -1}"
    case "$other" in [2367]) return 1 ;; esac
    case "$grp" in [2367]) return 1 ;; esac
    return 0
}

validate_backup() {
    safe_path_chars "$BACKUP_DIR" || { log "unsafe characters in backup path"; return 1; }
    case "$BACKUP_DIR" in
        /*) ;;
        *) log "backup path is not absolute"; return 1 ;;
    esac
    local root="$ROOT_STATE"
    safe_path_chars "$root" || { log "unsafe characters in root path"; return 1; }
    local base
    if [ -n "$root" ] && [ "$root" != "/" ]; then
        # Offline/fake-root mode: the whole tree lives under the test root.
        base="${root%/}"
        case "$BACKUP_DIR" in
            "$base"/*) ;;
            *) log "backup path is outside root $base"; return 1 ;;
        esac
        check_owner_and_mode "$base" || { log "root ownership or mode rejected: $base"; return 1; }
    else
        base="/private/var/db/nullarc-installer"
        case "$BACKUP_DIR" in
            "$base"/*) ;;
            *) log "backup path is outside $base"; return 1 ;;
        esac
    fi
    check_owner_and_mode "$base" || { log "state/backup base ownership or mode rejected: $base"; return 1; }
    local rest part p
    rest="${BACKUP_DIR#"$base"/}"
    p="$base"
    while [ -n "$rest" ]; do
        part="${rest%%/*}"
        if [ "$part" = "$rest" ]; then rest=""; else rest="${rest#*/}"; fi
        [ -n "$part" ] || continue
        p="$p/$part"
        [ ! -L "$p" ] || { log "symlink component in backup path: $p"; return 1; }
        [ -d "$p" ] && check_owner_and_mode "$p" || { log "backup path component ownership or mode rejected: $p"; return 1; }
    done
    [ -d "$BACKUP_DIR" ] || { log "backup directory missing: $BACKUP_DIR"; return 1; }
    check_owner_and_mode "$BACKUP_DIR" || { log "backup directory ownership or mode rejected"; return 1; }
    local manifest="$BACKUP_DIR/manifest.json"
    [ -f "$manifest" ] && [ ! -L "$manifest" ] || { log "backup manifest missing or symlink"; return 1; }
    check_owner_and_mode "$manifest" || { log "backup manifest ownership or mode rejected"; return 1; }
    local got
    got="$("$SHASUM_BIN" -a 256 "$manifest" 2>/dev/null | awk '{print $1}')"
    if [ "$got" != "$MANIFEST_SHA256" ]; then
        log "backup manifest sha256 mismatch"
        return 1
    fi
    return 0
}

boot_ok_matches() {
    local uuid=$1 value
    [ -f "$BOOT_OK" ] && [ ! -L "$BOOT_OK" ] || return 1
    value="$(tr -d '[:space:]' <"$BOOT_OK" 2>/dev/null || true)"
    [ -n "$uuid" ] && [ "$value" = "$uuid" ]
}

should_restore() {
    local count
    if [ -e "$TRIGGER" ]; then
        return 0
    fi
    count="$(cat "$FAIL_COUNT" 2>/dev/null | tr -d '[:space:]' || true)"
    if is_int "${count:-}" && [ "$count" -ge 2 ]; then
        return 0
    fi
    return 1
}

cleanup_self() {
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY_RUN: remove $PLIST $SCRIPT $ALT_SCRIPT"
        return 0
    fi
    rm -f "$PLIST" "$SCRIPT" "$ALT_SCRIPT" 2>/dev/null || true
    log "lastgood self-cleaned: removed its plist and script"
}

write_restored_json() {
    local uuid=$1
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY_RUN: write $RESTORED_JSON"
        return 0
    fi
    mkdir -p "$(dirname "$RESTORED_JSON")" 2>/dev/null || true
    {
        printf '{\n'
        printf '  "schema": "nullarc-lastgood-restored/1",\n'
        printf '  "restored_utc": "%s",\n' "$(date -u '+%Y-%m-%dT%H:%M:%SZ')"
        printf '  "backup_dir": "%s",\n' "$BACKUP_DIR"
        printf '  "root": "%s",\n' "$ROOT_STATE"
        printf '  "boot_uuid": "%s",\n' "$uuid"
        printf '  "status": "restored"\n'
        printf '}\n'
    } >"$RESTORED_JSON" 2>/dev/null || { log "WARN: cannot write $RESTORED_JSON"; return 1; }
    chmod 600 "$RESTORED_JSON" 2>/dev/null || true
    return 0
}

mark_restore_incomplete() {
    if [ "$DRY_RUN" = "1" ]; then
        return 0
    fi
    mkdir -p "$(dirname "$RESTORE_INCOMPLETE")" 2>/dev/null || true
    date -u '+%Y-%m-%dT%H:%M:%SZ' >"$RESTORE_INCOMPLETE" 2>/dev/null || true
    chmod 600 "$RESTORE_INCOMPLETE" 2>/dev/null || true
}

do_restore() {
    local uuid=$1 count=0
    if [ -f "$FAIL_COUNT" ]; then
        count="$(tr -d '[:space:]' <"$FAIL_COUNT" 2>/dev/null || echo 0)"
    fi
    log "lastgood triggered (fail-count=${count:-0}, trigger=$([ -e "$TRIGGER" ] && echo present || echo absent))"
    if ! validate_backup; then
        log "recorded backup failed validation; refusing automatic rollback"
        exit 1
    fi
    local args
    args="rollback --backup $BACKUP_DIR"
    if [ -n "$ROOT_STATE" ]; then
        args="rollback --root $ROOT_STATE --backup $BACKUP_DIR"
    fi
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY_RUN: $CTL $args"
        cleanup_self
        exit 0
    fi
    local rc=0
    if [ -x "$CTL" ] && [ "${CTL%.py}" = "$CTL" ]; then
        "$CTL" $args >>"$LOG" 2>&1 || rc=$?
    else
        "$PYTHON_BIN" -B "$CTL" $args >>"$LOG" 2>&1 || rc=$?
    fi
    if [ "$rc" -ne 0 ]; then
        log "ERROR: nullarc-ctl rollback failed (rc=$rc); keeping lastgood armed"
        mark_restore_incomplete
        exit 1
    fi
    log "rollback completed from $BACKUP_DIR"
    write_restored_json "$uuid"
    mkdir -p "$STATE_DIR" 2>/dev/null || true
    printf '0\n' >"$FAIL_COUNT" 2>/dev/null || true
    rm -f "$TRIGGER" "$BOOT_OK" 2>/dev/null || true
    cleanup_self
    log "requesting reboot after lastgood restore: $SHUTDOWN_BIN -r now"
    "$SHUTDOWN_BIN" -r now >/dev/null 2>&1 || log "WARN: shutdown command failed"
    exit 0
}

BOOT_UUID="$(boot_uuid)"
log "start (boot_uuid=${BOOT_UUID:-unknown}, dry_run=$DRY_RUN)"

if ! load_state; then
    log "ERROR: lastgood state file missing or invalid; exiting without action"
    exit 1
fi
if [ -n "$ROOT_ENV" ]; then
    ROOT_STATE="$ROOT_ENV"
fi
[ -n "$ROOT_STATE" ] || ROOT_STATE=""

if boot_ok_matches "$BOOT_UUID"; then
    log "boot-ok matches current boot ($BOOT_UUID); stack is healthy"
    cleanup_self
    exit 0
fi

if should_restore; then
    do_restore "$BOOT_UUID"
fi

DEADLINE=$(( $(date +%s) + WAIT_S ))
while :; do
    if boot_ok_matches "$BOOT_UUID"; then
        log "boot-ok recorded during wait; stack is healthy"
        cleanup_self
        exit 0
    fi
    if should_restore; then
        do_restore "$BOOT_UUID"
    fi
    NOW="$(date +%s)"
    if [ "$NOW" -ge "$DEADLINE" ]; then
        break
    fi
    "$SLEEP_BIN" "$POLL_S" >/dev/null 2>&1 || true
done

log "no boot-ok yet and no lastgood trigger; staying armed for the next boot"
exit 0
