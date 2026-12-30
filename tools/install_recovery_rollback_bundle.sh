#!/bin/sh
# Install a Recovery entrypoint and versioned rollback script.
set -eu
root=
release=
while [ $# -gt 0 ]; do
 case "$1" in
  --root) [ $# -ge 2 ] || exit 2; root=$2; shift ;;
  --release) [ $# -ge 2 ] || exit 2; release=$2; shift ;;
  *) echo "unknown option: $1" >&2; exit 2 ;;
 esac
 shift
done
[ -n "$root" ] && [ -n "$release" ] || { echo "--root and --release are required" >&2; exit 2; }
case "$root" in /*) ;; *) exit 2 ;; esac
base=$root/Users/Shared/nullarc-rollback
release_dir=$base/$release
mkdir -p "$release_dir/rollback-swapped-out"
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
/bin/cp "$script_dir/nullarc_recovery_rollback.sh" "$release_dir/rollback.sh"
/bin/chmod 755 "$release_dir/rollback.sh"
cat > "$base/rollback-latest.sh" <<'ENTRY'
#!/bin/sh
set -eu
case "$0" in */*) d=${0%/*} ;; *) d=. ;; esac
exec "$d/RELEASE_TOKEN/rollback.sh" "$@"
ENTRY
sed "s|RELEASE_TOKEN|$release|" "$base/rollback-latest.sh" > "$base/rollback-latest.sh.tmp"
/bin/mv "$base/rollback-latest.sh.tmp" "$base/rollback-latest.sh"
/bin/chmod 755 "$base/rollback-latest.sh"
