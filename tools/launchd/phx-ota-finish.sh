#!/bin/bash
# One-shot post-OTA completion hook installed by `nullarc-ctl ota-prepare`.
# Delegates to `nullarc_ctl.py ota-finish` with root/offline overrides so the
# whole state machine stays in the tested Python library.
set -u

STATE_DIR="${PHX_OTA_STATE_DIR:-/private/var/db/nullarc-installer}"
LOG="${PHX_OTA_LOG:-/var/log/phx-ota-finish.log}"
CTL="${PHX_OTA_CTL:-/Library/Application Support/NullArc/nullarc/nullarc_ctl.py}"
PYTHON_BIN="${PHX_OTA_PYTHON:-/usr/bin/python3}"
ROOT="${PHX_OTA_ROOT:-}"
DRY_RUN="${PHX_OTA_DRY_RUN:-0}"
AUTO_REBOOT="${PHX_OTA_AUTO_REBOOT:-1}"
WAIT_READY_S="${PHX_OTA_WAIT_READY_S:-0}"
POLL_S="${PHX_OTA_POLL_S:-5}"
SLEEP_BIN="${PHX_OTA_SLEEP_BIN:-sleep}"

log() {
    local ts
    ts="$(date '+%F %T')"
    printf '%s [phx-ota-finish] %s\n' "$ts" "$*" >>"$LOG" 2>/dev/null || true
    printf '%s [phx-ota-finish] %s\n' "$ts" "$*"
}

mkdir -p "$STATE_DIR" 2>/dev/null || true

if [ "$WAIT_READY_S" -gt 0 ] 2>/dev/null; then
    DEADLINE=$(( $(date +%s) + WAIT_READY_S ))
    while [ ! -f "$STATE_DIR/ota-pending.json" ] && [ "$(date +%s)" -lt "$DEADLINE" ]; do
        "$SLEEP_BIN" "$POLL_S" >/dev/null 2>&1 || true
    done
fi

ARGS=(ota-finish)
[ -n "$ROOT" ] && ARGS+=(--root "$ROOT")
[ "$DRY_RUN" = "1" ] && ARGS+=(--dry-run)
[ "$AUTO_REBOOT" = "1" ] && ARGS+=(--auto-reboot)

log "start: ${ARGS[*]}"
RC=0
if [ -x "$CTL" ] && [ "${CTL%.py}" = "$CTL" ]; then
    "$CTL" "${ARGS[@]}" >>"$LOG" 2>&1 || RC=$?
else
    "$PYTHON_BIN" -B "$CTL" "${ARGS[@]}" >>"$LOG" 2>&1 || RC=$?
fi
log "finished rc=$RC"
exit "$RC"
