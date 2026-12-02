#!/bin/bash
# Install and activate the standalone local.nullarc.phx-power-tune LaunchDaemon.
# Zero EFI, kext and phxboot edits: the daemon only writes sysctls at boot.
#
# --stage installs the files and persistently enables the label for the NEXT boot without bootstrapping
# the job into the current domain, so a trial cutover does not run the daemon on the old kernel or the
# current desktop. The default (no flag) keeps the original install-and-bootstrap behavior.
set -euo pipefail

KIT_DIR="$(cd "$(dirname "$0")" && pwd)"
LABEL="local.nullarc.phx-power-tune"
SCRIPT_DIR="/Library/Application Support/Nullarc"
SCRIPT_DST="$SCRIPT_DIR/phx-power-tune.sh"
CONF_DST="/Library/Preferences/${LABEL}.conf"
PLIST_DST="/Library/LaunchDaemons/${LABEL}.plist"
STAGE=0

while [ $# -gt 0 ]; do
    case "$1" in
        --stage) STAGE=1 ;;
        *) echo "usage: $0 [--stage]" >&2; exit 2 ;;
    esac
    shift
done

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: run as root" >&2
    exit 1
fi

plutil -lint "$KIT_DIR/${LABEL}.plist" >/dev/null
bash -n "$KIT_DIR/phx-power-tune.sh"
bash -n "$KIT_DIR/install.sh"
bash -n "$KIT_DIR/uninstall.sh"

mkdir -p "$SCRIPT_DIR"
chown root:wheel "$SCRIPT_DIR"
chmod 0755 "$SCRIPT_DIR"

install -o root -g wheel -m 0755 "$KIT_DIR/phx-power-tune.sh" "$SCRIPT_DST"
if [ ! -f "$CONF_DST" ]; then
    install -o root -g wheel -m 0644 "$KIT_DIR/${LABEL}.conf" "$CONF_DST"
else
    echo "KEEPING EXISTING CONFIG: $CONF_DST"
fi
install -o root -g wheel -m 0644 "$KIT_DIR/${LABEL}.plist" "$PLIST_DST"
plutil -lint "$PLIST_DST" >/dev/null

# Reload cleanly into the system domain. --stage instead keeps the job out of the current domain and only
# persists the enable bit for the next boot (launchd loads /Library/LaunchDaemons at boot).
launchctl bootout "system/${LABEL}" 2>/dev/null || true
launchctl enable "system/${LABEL}"
if [ "$STAGE" = "1" ]; then
    echo "STAGED FOR NEXT BOOT (not bootstrapped): system/${LABEL}"
    exit 0
fi
launchctl bootstrap system "$PLIST_DST"
echo "INSTALLED AND BOOTSTRAPPED: system/${LABEL}"
