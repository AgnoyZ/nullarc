#!/bin/sh
# Recovery-compatible rollback entrypoint with a tab-separated manifest.
set -eu
dry_run=0
target_root=
backup_dir=
while [ "$#" -gt 0 ]; do
    case "$1" in
        --dry-run) dry_run=1 ;;
        --root) [ "$#" -ge 2 ] || exit 2; target_root=$2; shift ;;
        -*) echo "unknown option: $1" >&2; exit 2 ;;
        *) [ -z "$backup_dir" ] || exit 2; backup_dir=$1 ;;
    esac
    shift
done
case "$0" in */*) script_dir=${0%/*} ;; *) script_dir=. ;; esac
[ -n "$script_dir" ] || script_dir=/
case "$backup_dir" in '') backup_dir=$script_dir ;; /*) ;; *) backup_dir=$script_dir/$backup_dir ;; esac
if [ -z "$target_root" ]; then
    case "$script_dir" in
        */Users/Shared/nullarc-rollback) target_root=${script_dir%/Users/Shared/nullarc-rollback} ;;
        */Users/Shared/nullarc-rollback/*) target_root=${script_dir%/Users/Shared/nullarc-rollback/*} ;;
        *)
            if [ -d /System/Library/CoreServices ]; then target_root=
            else echo "cannot infer Recovery Data-volume root, pass --root" >&2; exit 2
            fi
            ;;
    esac
fi
case "$target_root" in ''|/) root_prefix= ;; /*) root_prefix=${target_root%/} ;; *) echo "--root must be absolute" >&2; exit 2 ;; esac
manifest=$backup_dir/rollback-manifest.tsv
[ -r "$manifest" ] || { echo "missing manifest: $manifest" >&2; exit 1; }
tab=$(printf '\t')
verify_file() {
    verify_output=$(/usr/bin/shasum -a 256 "$1") || return 1
    verify_actual=${verify_output%% *}
    [ -f "$1" ] && [ "$verify_actual" = "$2" ]
}
safe_relative() {
    case "$1" in ''|/*|..|../*|*/../*|*/..) return 1 ;; *) return 0 ;; esac
}
entry_count=0
while IFS="$tab" read -r expected_hash relative_path target_path extra; do
    [ -z "${extra:-}" ] || { echo "malformed manifest row" >&2; exit 1; }
    [ -n "$expected_hash" ] || {
        [ -z "$relative_path$target_path" ] || { echo "malformed manifest row" >&2; exit 1; }
        continue
    }
    [ "${#expected_hash}" -eq 64 ] || { echo "invalid manifest hash" >&2; exit 1; }
    case "$expected_hash" in *[!0123456789abcdefABCDEF]*) echo "invalid manifest hash" >&2; exit 1 ;; esac
    safe_relative "$relative_path" || { echo "invalid backup path" >&2; exit 1; }
    case "$target_path" in /*) ;; *) echo "target must be absolute" >&2; exit 1 ;; esac
    case "$target_path" in */../*|*/..|/../*|/..) echo "invalid target path" >&2; exit 1 ;; esac
    [ -n "$relative_path" ] && [ -n "$target_path" ] || { echo "malformed manifest row" >&2; exit 1; }
    verify_file "$backup_dir/$relative_path" "$expected_hash" || { echo "backup hash mismatch: $relative_path" >&2; exit 1; }
    entry_count=$((entry_count + 1))
done < "$manifest"
[ "$entry_count" -gt 0 ] || { echo "manifest has no entries" >&2; exit 1; }
while IFS="$tab" read -r expected_hash relative_path target_path extra; do
    [ -n "$expected_hash" ] || continue
    live_path=$root_prefix$target_path
    saved_path=$backup_dir/$relative_path
    parent_dir=${live_path%/*}
    leaf=${live_path##*/}
    stage_path=$parent_dir/.$leaf.rollback-stage.$$
    out_path=$backup_dir/rollback-swapped-out/$relative_path
    if [ "$dry_run" -eq 1 ]; then
        echo "would stage $saved_path beside $live_path"
        echo "would preserve current target at $out_path and restore verified backup"
        continue
    fi
    [ -d "$parent_dir" ] || { echo "target parent missing: $parent_dir" >&2; exit 1; }
    out_parent=${out_path%/*}
    [ -d "$out_parent" ] || { echo "swapped-out parent missing: $out_parent" >&2; exit 1; }
    /usr/bin/ditto "$saved_path" "$stage_path"
    if [ -e "$live_path" ] || [ -L "$live_path" ]; then /bin/mv "$live_path" "$out_path"; fi
    /bin/mv "$stage_path" "$live_path"
    verify_file "$live_path" "$expected_hash" || { echo "restored hash mismatch: $target_path" >&2; exit 1; }
done < "$manifest"
if [ "$dry_run" -eq 1 ]; then echo "rollback dry-run PASS ($entry_count entries)"; else echo "rollback restore PASS ($entry_count entries)"; fi
