#!/bin/bash
# nullarc unified installer / audit / rollback entry point.
#
#   sudo tools/nullarc-ctl.sh audit
#   sudo tools/nullarc-ctl.sh install --dry-run --stage-dir /path/to/release
#   sudo tools/nullarc-ctl.sh install --stage-dir /path/to/release
#   sudo tools/nullarc-ctl.sh rollback --backup /private/var/db/nullarc-installer/<stamp>
#   sudo tools/nullarc-ctl.sh uninstall
#
# See tools/installer/README.md.  The implementation is Python (no third-party
# modules) so the transaction, inode and manifest logic is testable offline.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
exec python3 -B "$HERE/installer/nullarc_ctl.py" "$@"
