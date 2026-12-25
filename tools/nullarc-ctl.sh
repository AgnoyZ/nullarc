#!/bin/bash
# nullarc unified installer / audit / rollback compatibility entry point.
#
# PRIMARY CLI: tools/nullarc-ctl (unified operations CLI)
#   doctor · preflight · setup · oc-patch · menu · diag · ota-check ·
#   reseal · trust-sync · swap · rollback · unpatch · repatch · install ·
#   daemon-consolidate
#
# This shim keeps 100% backwards compatibility for the legacy installer
# toolkit subcommands:
#   sudo tools/nullarc-ctl.sh audit
#   sudo tools/nullarc-ctl.sh install --dry-run --stage-dir /path/to/release
#   sudo tools/nullarc-ctl.sh install --stage-dir /path/to/release
#   sudo tools/nullarc-ctl.sh rollback --backup /private/var/db/nullarc-installer/<stamp>
#   sudo tools/nullarc-ctl.sh uninstall
#
# See tools/installer/README.md and docs/NULLARC-CTL.md.  The implementation is
# Python (no third-party modules) so the transaction, inode and manifest logic
# is testable offline.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)

usage() {
    cat <<'EOF'
nullarc-ctl.sh — compatibility entrypoint

Primary CLI: tools/nullarc-ctl (unified operations CLI)
  preflight · setup · oc-patch · menu · doctor · diag · ota-check · reseal ·
  trust-sync · swap · rollback · unpatch · repatch · install · daemon-consolidate

The legacy installer toolkit commands remain fully supported through this shim:
  sudo tools/nullarc-ctl.sh audit
  sudo tools/nullarc-ctl.sh install --dry-run --stage-dir /path/to/release
  sudo tools/nullarc-ctl.sh rollback --backup /private/var/db/nullarc-installer/<stamp>
  sudo tools/nullarc-ctl.sh uninstall

See tools/installer/README.md and docs/NULLARC-CTL.md.
EOF
}

case "${1:-}" in
    -h|--help)
        usage
        echo
        exec python3 -B "$HERE/installer/nullarc_ctl.py" --help
        ;;
    setup|preflight|oc-patch|doctor|menu|tui|diag|ota-check|reseal|trust-sync|swap|unpatch|repatch|daemon-consolidate)
        exec "$HERE/nullarc-ctl" "$@"
        ;;
esac
exec python3 -B "$HERE/installer/nullarc_ctl.py" "$@"
