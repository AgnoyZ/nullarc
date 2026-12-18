#!/bin/sh
# SPDX-License-Identifier: MIT
#
# recovery-rescue.sh — Zero-dependency macOS Recovery Terminal rescue tool for NullArc.
#
# Designed to run directly inside macOS Recovery (/bin/sh or /bin/bash) with NO python3,
# NO Homebrew, and NO network access. Defaults strictly to --dry-run (zero mutations).
#
# Modes:
#   --safe-mode               Write all NullArc kill-switches under /Users/Shared/gpu and
#                             disable non-essential NullArc LaunchDaemons so macOS boots
#                             cleanly to a minimal rescue desktop without wiping data.
#   --restore-backup          Restore NVMTLDriver.bundle, libphxvcnvt.dylib,
#                             libnullarc_air_nir.dylib, NMTrustList.kext, and
#                             AuxiliaryKernelExtensions.kc from a verified rollback
#                             snapshot under /private/var/db/nullarc-*.
#   --restore-efi <efi-disk>  Mount EFI partition via diskutil (handling volume names with
#                             spaces such as "NO NAME"), restore backed-up
#                             OC/Kexts/PhxBringup.kext and/or OC/config.plist, and unmount.
#
# Usage:
#   sh tools/recovery-rescue.sh --safe-mode [--volume /Volumes/Macintosh\ HD] [--dry-run|--apply]
#   sh tools/recovery-rescue.sh --restore-backup [--volume <vol>] [--backup-dir <dir>] [--dry-run|--apply]
#   sh tools/recovery-rescue.sh --restore-efi disk0s1 [--backup-dir <dir>] [--dry-run|--apply]

set -eu

# ---------------------------------------------------------------------------
# Configurable binaries (override in offline unit tests via environment vars)
# ---------------------------------------------------------------------------
DISKUTIL_BIN="${NULLARC_DISKUTIL_BIN:-diskutil}"
DITTO_BIN="${NULLARC_DITTO_BIN:-ditto}"
PLUTIL_BIN="${NULLARC_PLUTIL_BIN:-plutil}"
VOLUMES_ROOT="${NULLARC_VOLUMES_ROOT:-/Volumes}"

# ---------------------------------------------------------------------------
# Defaults & state
# ---------------------------------------------------------------------------
MODE=""
APPLY=0
VOLUME=""
BACKUP_DIR=""
EFI_DISK=""
EFI_BACKUP_DIR=""
VERBOSE=0

# Required kill-switches for --safe-mode (plus global park switches)
SAFE_MODE_KILL_SWITCHES="
phxzc-off
phxzc-async-off
phxhwcursor-off
phxpm-off
phxvcn-off
phxvcn-gpuvm-off
phxgfxoff-off
phxsdma-off
phx-off
"

# Non-essential NullArc LaunchDaemons disabled during --safe-mode
# (moved aside with .disabled-rescue suffix rather than deleted, so rollback is lossless)
NON_ESSENTIAL_DAEMONS="
local.nullarc.phx-zerocopy.plist
local.nullarc.phx-power-tune.plist
local.nullarc.phx-vcn.plist
local.nullarc.phx-m2-rearm.plist
local.nullarc.boot.plist
local.nullarc.bootguard.plist
local.nullarc.lastgood.plist
local.nullarc.ota-finish.plist
local.phxv2startup.plist
local.phxboot.plist
"

# ---------------------------------------------------------------------------
# Logging & helpers
# ---------------------------------------------------------------------------
log() {
    printf '[nullarc-rescue] %s\n' "$*"
}

warn() {
    printf '[nullarc-rescue] WARN: %s\n' "$*" >&2
}

die() {
    printf '[nullarc-rescue] ERROR: %s\n' "$*" >&2
    exit 1
}

usage() {
    cat <<'EOF'
NullArc macOS Recovery Rescue Tool (zero dependencies, --dry-run default)

Usage:
  recovery-rescue.sh <mode> [options]

Modes (choose one):
  --safe-mode                 Write all NullArc kill-switches and disable non-essential
                              NullArc LaunchDaemons for a clean minimal rescue boot.
  --restore-backup            Restore NVMTLDriver.bundle, libphxvcnvt.dylib,
                              libnullarc_air_nir.dylib, NMTrustList.kext, and
                              AuxiliaryKernelExtensions.kc from a verified backup.
  --restore-efi <efi-disk>    Mount EFI partition (e.g. disk0s1), restore backed-up
                              OC/Kexts/PhxBringup.kext and/or OC/config.plist, unmount.

Options:
  --volume <mount-point>      Target macOS Data/root volume (auto-detects
                              /Volumes/Macintosh HD or Data volume if omitted).
  --backup-dir <dir>          Explicit rollback snapshot directory (auto-discovers
                              latest <volume>/private/var/db/nullarc-* if omitted).
  --efi-backup-dir <dir>      Explicit directory containing OC/Kexts/PhxBringup.kext
                              and/or OC/config.plist (defaults to --backup-dir).
  --dry-run                   Print planned actions without writing anything (DEFAULT).
  --apply                     Execute the rescue actions on the target volume/EFI.
  --verbose                   Print extra diagnostic details.
  -h, --help                  Show this help text.
EOF
}

# Validate that a path does not contain '..' traversal segments
check_no_traversal() {
    case "$1" in
        *'/../'*|*'/'..|..'/'*|..)
            die "refusing path with parent-directory traversal: $1"
            ;;
    esac
}

# Remove trailing slashes except for bare "/"
trim_slash() {
    p="$1"
    while [ "$p" != "/" ] && [ "${p%/}" != "$p" ]; do
        p="${p%/}"
    done
    printf '%s' "$p"
}

# ---------------------------------------------------------------------------
# Volume & backup auto-discovery
# ---------------------------------------------------------------------------
detect_target_volume() {
    if [ -n "$VOLUME" ]; then
        VOLUME=$(trim_slash "$VOLUME")
        check_no_traversal "$VOLUME"
        [ -d "$VOLUME" ] || die "specified --volume does not exist: $VOLUME"
        return 0
    fi

    # 1. Standard macOS Recovery mount names (prefer Data volume if split)
    for cand in \
        "$VOLUMES_ROOT/Macintosh HD - Data" \
        "$VOLUMES_ROOT/Macintosh HD" \
        "$VOLUMES_ROOT/macOS - Data" \
        "$VOLUMES_ROOT/macOS"
    do
        if [ -d "$cand/Users/Shared" ] || [ -d "$cand/Library/LaunchDaemons" ] || [ -d "$cand/private/var/db" ]; then
            VOLUME=$(trim_slash "$cand")
            log "Auto-detected target volume: $VOLUME"
            return 0
        fi
    done

    # 2. Scan mounted volumes under VOLUMES_ROOT for NullArc markers
    if [ -d "$VOLUMES_ROOT" ]; then
        for cand in "$VOLUMES_ROOT"/*; do
            [ -d "$cand" ] || continue
            if [ -d "$cand/Users/Shared/gpu" ] || [ -d "$cand/Library/GPUBundles" ]; then
                VOLUME=$(trim_slash "$cand")
                log "Auto-detected NullArc volume: $VOLUME"
                return 0
            fi
        done
    fi

    die "could not auto-detect macOS target volume under $VOLUMES_ROOT; pass --volume <mount-point>"
}

# Map an absolute system path onto the mounted target volume
vol_path() {
    rel="$1"
    # Strip leading slash
    rel="${rel#/}"
    if [ "$VOLUME" = "/" ]; then
        printf '/%s' "$rel"
    else
        printf '%s/%s' "$VOLUME" "$rel"
    fi
}

# Auto-discover latest <volume>/private/var/db/nullarc-* rollback directory
discover_backup_dir() {
    if [ -n "$BACKUP_DIR" ]; then
        BACKUP_DIR=$(trim_slash "$BACKUP_DIR")
        check_no_traversal "$BACKUP_DIR"
        [ -d "$BACKUP_DIR" ] || die "specified --backup-dir does not exist: $BACKUP_DIR"
        return 0
    fi

    db_dir=$(vol_path "/private/var/db")
    [ -d "$db_dir" ] || die "cannot search for backups: $db_dir does not exist (pass --backup-dir)"

    # Lexicographical sort of timestamped nullarc-* directories, skipping lock/state-only dirs
    best=""
    for d in "$db_dir"/nullarc-*; do
        [ -d "$d" ] || continue
        base="${d##*/}"
        # Skip installer metadata-only directory unless it actually holds backup payloads
        if [ "$base" = "nullarc-installer" ] || [ "$base" = "nullarc-ctl" ]; then
            # Check for nested timestamped snapshots inside nullarc-installer/backups or nullarc-ctl/backups
            for sub in "$d"/backup-* "$d"/backups/* "$d"/swap-*; do
                [ -d "$sub" ] || continue
                best="$sub"
            done
            continue
        fi
        best="$d"
    done

    [ -n "$best" ] || die "no rollback snapshot found under $db_dir/nullarc-*; pass --backup-dir <dir>"
    BACKUP_DIR=$(trim_slash "$best")
    log "Auto-discovered latest backup snapshot: $BACKUP_DIR"
}

# Locate an artifact inside BACKUP_DIR across supported snapshot layouts
# Usage: find_in_backup <var-name> <candidate1> [candidate2 ...]
find_in_backup() {
    var_name="$1"
    shift
    found=""
    for rel in "$@"; do
        cand="$BACKUP_DIR/$rel"
        if [ -e "$cand" ] && [ ! -L "$cand" ]; then
            found="$cand"
            break
        fi
    done
    eval "$var_name=\$found"
}

# Copy a file or directory safely (prefer ditto on macOS, fallback to cp -Rp)
safe_copy_tree() {
    src="$1"
    dst="$2"
    dst_parent=$(dirname "$dst")
    tmp_dst="${dst}.rescue-tmp.$$"
    prev_dst="${dst}.rescue-prev.$$"

    mkdir -p "$dst_parent"
    rm -rf "$tmp_dst" "$prev_dst"

    if [ -d "$src" ]; then
        if command -v "$DITTO_BIN" >/dev/null 2>&1; then
            "$DITTO_BIN" "$src" "$tmp_dst"
        else
            cp -Rp "$src" "$tmp_dst"
        fi
    else
        cp -p "$src" "$tmp_dst"
    fi

    # Atomic-style swap on target volume (Recovery has no running WindowServer)
    if [ -e "$dst" ] || [ -L "$dst" ]; then
        mv "$dst" "$prev_dst"
    fi
    if mv "$tmp_dst" "$dst"; then
        rm -rf "$prev_dst"
    else
        # Roll back move if rename failed
        if [ -e "$prev_dst" ]; then
            mv "$prev_dst" "$dst" || true
        fi
        rm -rf "$tmp_dst" || true
        die "failed to move restored artifact into place: $dst"
    fi
}

# ---------------------------------------------------------------------------
# Mode 1: --safe-mode
# ---------------------------------------------------------------------------
run_safe_mode() {
    detect_target_volume

    gpu_dir=$(vol_path "/Users/Shared/gpu")
    ld_dir=$(vol_path "/Library/LaunchDaemons")
    mode_tag="DRY-RUN"
    [ "$APPLY" -eq 1 ] && mode_tag="APPLY"

    log "=== Mode 1: Safe Mode Rescue [$mode_tag] ==="
    log "Target volume: $VOLUME"
    log "Kill-switch directory: $gpu_dir"

    if [ "$APPLY" -eq 1 ]; then
        mkdir -p "$gpu_dir"
    else
        log "DRY-RUN: would ensure directory exists: $gpu_dir"
    fi

    sw_count=0
    for sw in $SAFE_MODE_KILL_SWITCHES; do
        sw_path="$gpu_dir/$sw"
        sw_count=$((sw_count + 1))
        if [ "$APPLY" -eq 1 ]; then
            printf 'disabled by recovery-rescue.sh --safe-mode\n' > "$sw_path"
            chmod 0644 "$sw_path" 2>/dev/null || true
            log "Wrote kill-switch: $sw_path"
        else
            log "DRY-RUN: would write kill-switch: $sw_path"
        fi
    done

    # Remove stale pending markers that could trigger auto-retry loops
    for marker in \
        "/var/db/phxboot.pending" \
        "/private/var/db/phxboot.pending" \
        "/var/db/phxzc.pending" \
        "/private/var/db/phxzc.pending" \
        "/var/db/phxgfxoff.pending" \
        "/private/var/db/phxgfxoff.pending" \
        "/var/db/phxvcn.pending" \
        "/private/var/db/phxvcn.pending"
    do
        m_path=$(vol_path "$marker")
        if [ -f "$m_path" ]; then
            if [ "$APPLY" -eq 1 ]; then
                rm -f "$m_path"
                log "Cleared pending boot marker: $m_path"
            else
                log "DRY-RUN: would clear pending boot marker: $m_path"
            fi
        fi
    done

    # Disable non-essential NullArc LaunchDaemons (reversible rename, zero data loss)
    disabled_count=0
    if [ -d "$ld_dir" ]; then
        for plist in $NON_ESSENTIAL_DAEMONS; do
            p_path="$ld_dir/$plist"
            if [ -f "$p_path" ]; then
                disabled_count=$((disabled_count + 1))
                dst_path="${p_path}.disabled-rescue"
                if [ "$APPLY" -eq 1 ]; then
                    mv "$p_path" "$dst_path"
                    log "Disabled LaunchDaemon: $p_path -> $dst_path"
                else
                    log "DRY-RUN: would disable LaunchDaemon: $p_path -> $dst_path"
                fi
            fi
        done
    else
        warn "LaunchDaemons directory not found at $ld_dir (skipping daemon disable)"
    fi

    log "Safe-mode summary [$mode_tag]: kill_switches=$sw_count daemons_matched=$disabled_count"
    if [ "$APPLY" -eq 0 ]; then
        log "No changes were made (--dry-run). Re-run with --apply to commit."
    else
        log "Safe mode applied. Reboot to enter minimal rescue desktop."
    fi
}

# ---------------------------------------------------------------------------
# Mode 2: --restore-backup
# ---------------------------------------------------------------------------
run_restore_backup() {
    detect_target_volume
    discover_backup_dir

    mode_tag="DRY-RUN"
    [ "$APPLY" -eq 1 ] && mode_tag="APPLY"

    log "=== Mode 2: Restore Rollback Backup [$mode_tag] ==="
    log "Target volume: $VOLUME"
    log "Backup source: $BACKUP_DIR"

    # Discover every backed-up artifact BEFORE mutating any target file (fail-closed)
    SRC_NVMTL=""
    SRC_VCNVT=""
    SRC_AIR_NIR=""
    SRC_NMTRUSTLIST=""
    SRC_AUXKC=""

    find_in_backup SRC_NVMTL \
        "PhxGPU/NVMTLDriver.bundle" \
        "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle" \
        "NVMTLDriver.bundle"

    find_in_backup SRC_VCNVT \
        "PhxGPU/nvmtl/libphxvcnvt.dylib" \
        "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libphxvcnvt.dylib" \
        "nvmtl/libphxvcnvt.dylib" \
        "libphxvcnvt.dylib"

    find_in_backup SRC_AIR_NIR \
        "PhxGPU/nvmtl/libnullarc_air_nir.dylib" \
        "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libnullarc_air_nir.dylib" \
        "nvmtl/libnullarc_air_nir.dylib" \
        "libnullarc_air_nir.dylib"

    find_in_backup SRC_NMTRUSTLIST \
        "Library/Extensions/NMTrustList.kext" \
        "NMTrustList.kext"

    find_in_backup SRC_AUXKC \
        "Library/KernelCollections/AuxiliaryKernelExtensions.kc" \
        "AuxiliaryKernelExtensions.kc"

    # Validate backup integrity BEFORE touching target (fail-closed on empty/corrupt backup)
    found_any=0
    if [ -n "$SRC_NVMTL" ]; then
        [ -f "$SRC_NVMTL/Contents/MacOS/NVMTLDriver" ] || \
            die "backup NVMTLDriver.bundle is incomplete (missing Contents/MacOS/NVMTLDriver): $SRC_NVMTL"
        found_any=$((found_any + 1))
    fi
    if [ -n "$SRC_VCNVT" ]; then
        [ -s "$SRC_VCNVT" ] || die "backup libphxvcnvt.dylib is empty: $SRC_VCNVT"
        found_any=$((found_any + 1))
    fi
    if [ -n "$SRC_AIR_NIR" ]; then
        [ -s "$SRC_AIR_NIR" ] || die "backup libnullarc_air_nir.dylib is empty: $SRC_AIR_NIR"
        found_any=$((found_any + 1))
    fi
    if [ -n "$SRC_NMTRUSTLIST" ]; then
        [ -f "$SRC_NMTRUSTLIST/Contents/Info.plist" ] || \
            die "backup NMTrustList.kext is incomplete (missing Contents/Info.plist): $SRC_NMTRUSTLIST"
        found_any=$((found_any + 1))
    fi
    if [ -n "$SRC_AUXKC" ]; then
        [ -s "$SRC_AUXKC" ] || die "backup AuxiliaryKernelExtensions.kc is empty: $SRC_AUXKC"
        found_any=$((found_any + 1))
    fi

    if [ "$found_any" -eq 0 ]; then
        die "backup verification failed: none of the expected NullArc artifacts were found in $BACKUP_DIR"
    fi

    # Fail closed if backup has a restore-incomplete marker
    if [ -e "$BACKUP_DIR/restore-incomplete" ]; then
        die "backup directory contains restore-incomplete marker; refusing to restore: $BACKUP_DIR"
    fi

    DST_NVMTL=$(vol_path "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle")
    DST_VCNVT=$(vol_path "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libphxvcnvt.dylib")
    DST_AIR_NIR=$(vol_path "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libnullarc_air_nir.dylib")
    DST_NMTRUSTLIST=$(vol_path "/Library/Extensions/NMTrustList.kext")
    DST_AUXKC=$(vol_path "/Library/KernelCollections/AuxiliaryKernelExtensions.kc")

    restored=0
    for item in \
        "NVMTLDriver.bundle|$SRC_NVMTL|$DST_NVMTL" \
        "libphxvcnvt.dylib|$SRC_VCNVT|$DST_VCNVT" \
        "libnullarc_air_nir.dylib|$SRC_AIR_NIR|$DST_AIR_NIR" \
        "NMTrustList.kext|$SRC_NMTRUSTLIST|$DST_NMTRUSTLIST" \
        "AuxiliaryKernelExtensions.kc|$SRC_AUXKC|$DST_AUXKC"
    do
        label="${item%%|*}"
        rest="${item#*|}"
        src="${rest%%|*}"
        dst="${rest#*|}"

        if [ -z "$src" ]; then
            [ "$VERBOSE" -eq 1 ] && log "Skipping absent optional item in backup: $label"
            continue
        fi

        if [ "$APPLY" -eq 1 ]; then
            safe_copy_tree "$src" "$dst"
            log "Restored $label: $src -> $dst"
        else
            log "DRY-RUN: would restore $label: $src -> $dst"
        fi
        restored=$((restored + 1))
    done

    log "Restore-backup summary [$mode_tag]: verified_items=$found_any restored=$restored"
    if [ "$APPLY" -eq 0 ]; then
        log "No changes were made (--dry-run). Re-run with --apply to commit."
    else
        log "Backup restored cleanly. Verify symlinks and reboot."
    fi
}

# ---------------------------------------------------------------------------
# Mode 3: --restore-efi <efi-disk>
# ---------------------------------------------------------------------------
parse_mount_point_from_diskutil() {
    # Extract everything after "Mount Point:" preserving spaces (e.g. "/Volumes/NO NAME")
    "$DISKUTIL_BIN" info "$1" 2>/dev/null | sed -n 's/^[[:space:]]*Mount Point:[[:space:]]*//p' | head -n 1
}

run_restore_efi() {
    [ -n "$EFI_DISK" ] || die "--restore-efi requires a disk identifier (e.g. disk0s1)"

    # Basic validation of disk identifier to reject shell metacharacters / traversal
    case "$EFI_DISK" in
        *[!A-Za-z0-9/_-]*)
            die "invalid EFI disk identifier: $EFI_DISK"
            ;;
    esac
    check_no_traversal "$EFI_DISK"

    mode_tag="DRY-RUN"
    [ "$APPLY" -eq 1 ] && mode_tag="APPLY"

    # Resolve EFI backup directory (explicit --efi-backup-dir, --backup-dir, or auto-discovered)
    if [ -n "$EFI_BACKUP_DIR" ]; then
        EFI_BACKUP_DIR=$(trim_slash "$EFI_BACKUP_DIR")
        check_no_traversal "$EFI_BACKUP_DIR"
        [ -d "$EFI_BACKUP_DIR" ] || die "specified --efi-backup-dir does not exist: $EFI_BACKUP_DIR"
        src_root="$EFI_BACKUP_DIR"
    else
        if [ -z "$BACKUP_DIR" ]; then
            detect_target_volume
            discover_backup_dir
        else
            BACKUP_DIR=$(trim_slash "$BACKUP_DIR")
            check_no_traversal "$BACKUP_DIR"
            [ -d "$BACKUP_DIR" ] || die "specified --backup-dir does not exist: $BACKUP_DIR"
        fi
        src_root="$BACKUP_DIR"
    fi

    # Locate backed-up EFI payloads BEFORE mounting or touching EFI (fail-closed)
    SRC_PHX_KEXT=""
    for rel in \
        "EFI/OC/Kexts/PhxBringup.kext" \
        "OC/Kexts/PhxBringup.kext" \
        "PhxBringup.kext"
    do
        if [ -d "$src_root/$rel" ] && [ ! -L "$src_root/$rel" ]; then
            SRC_PHX_KEXT="$src_root/$rel"
            break
        fi
    done

    SRC_CONFIG_PLIST=""
    for rel in \
        "EFI/OC/config.plist" \
        "OC/config.plist" \
        "config.plist"
    do
        if [ -f "$src_root/$rel" ] && [ ! -L "$src_root/$rel" ]; then
            SRC_CONFIG_PLIST="$src_root/$rel"
            break
        fi
    done

    if [ -z "$SRC_PHX_KEXT" ] && [ -z "$SRC_CONFIG_PLIST" ]; then
        die "no backed-up PhxBringup.kext or config.plist found under $src_root"
    fi

    if [ -n "$SRC_PHX_KEXT" ]; then
        [ -f "$SRC_PHX_KEXT/Contents/Info.plist" ] || \
            die "backed-up PhxBringup.kext is incomplete (missing Contents/Info.plist): $SRC_PHX_KEXT"
    fi

    if [ -n "$SRC_CONFIG_PLIST" ]; then
        [ -s "$SRC_CONFIG_PLIST" ] || die "backed-up config.plist is empty: $SRC_CONFIG_PLIST"
        if command -v "$PLUTIL_BIN" >/dev/null 2>&1; then
            "$PLUTIL_BIN" -lint "$SRC_CONFIG_PLIST" >/dev/null 2>&1 || \
                die "backed-up config.plist failed plutil -lint: $SRC_CONFIG_PLIST"
        fi
    fi

    log "=== Mode 3: Restore EFI Partition [$mode_tag] ==="
    log "EFI disk: $EFI_DISK"
    log "Backup source: $src_root"
    [ -n "$SRC_PHX_KEXT" ] && log "Found backup kext:   $SRC_PHX_KEXT"
    [ -n "$SRC_CONFIG_PLIST" ] && log "Found backup plist:  $SRC_CONFIG_PLIST"

    if [ "$APPLY" -eq 0 ]; then
        log "DRY-RUN: would mount $EFI_DISK via $DISKUTIL_BIN"
        [ -n "$SRC_PHX_KEXT" ] && log "DRY-RUN: would restore $SRC_PHX_KEXT -> <EFI>/EFI/OC/Kexts/PhxBringup.kext"
        [ -n "$SRC_CONFIG_PLIST" ] && log "DRY-RUN: would restore $SRC_CONFIG_PLIST -> <EFI>/EFI/OC/config.plist"
        log "DRY-RUN: would unmount $EFI_DISK cleanly via $DISKUTIL_BIN"
        log "No changes were made (--dry-run). Re-run with --apply to commit."
        return 0
    fi

    # Check if already mounted; mount via diskutil if not
    mounted_by_us=0
    efi_mount=$(parse_mount_point_from_diskutil "$EFI_DISK")
    if [ -z "$efi_mount" ]; then
        log "Mounting EFI partition $EFI_DISK..."
        "$DISKUTIL_BIN" mount "$EFI_DISK" >/dev/null || die "failed to mount EFI partition $EFI_DISK"
        mounted_by_us=1
        efi_mount=$(parse_mount_point_from_diskutil "$EFI_DISK")
    fi

    [ -n "$efi_mount" ] && [ -d "$efi_mount" ] || \
        die "EFI mount point unavailable after mounting $EFI_DISK"

    log "EFI mounted at: $efi_mount"

    # Always attempt unmount on exit when we mounted it
    efi_rc=0
    if [ ! -d "$efi_mount/EFI/OC" ]; then
        warn "expected OpenCore folder $efi_mount/EFI/OC does not exist"
        efi_rc=1
    else
        if [ -n "$SRC_PHX_KEXT" ]; then
            safe_copy_tree "$SRC_PHX_KEXT" "$efi_mount/EFI/OC/Kexts/PhxBringup.kext"
            log "Restored PhxBringup.kext -> $efi_mount/EFI/OC/Kexts/PhxBringup.kext"
        fi
        if [ -n "$SRC_CONFIG_PLIST" ]; then
            safe_copy_tree "$SRC_CONFIG_PLIST" "$efi_mount/EFI/OC/config.plist"
            log "Restored config.plist -> $efi_mount/EFI/OC/config.plist"
        fi
    fi

    # Unmount cleanly even if a restore check failed
    if [ "$mounted_by_us" -eq 1 ] || [ -n "$efi_mount" ]; then
        log "Unmounting EFI partition $EFI_DISK ($efi_mount)..."
        if ! "$DISKUTIL_BIN" unmount "$EFI_DISK" >/dev/null 2>&1; then
            # Fallback to unmounting by exact mount point (quoted for spaces like "NO NAME")
            "$DISKUTIL_BIN" unmount "$efi_mount" >/dev/null || \
                die "failed to unmount EFI partition $EFI_DISK ($efi_mount)"
        fi
        log "Unmounted EFI cleanly."
    fi

    [ "$efi_rc" -eq 0 ] || die "EFI restore aborted because $efi_mount/EFI/OC was missing"
    log "EFI restore complete."
}

# ---------------------------------------------------------------------------
# Argument parsing
# ---------------------------------------------------------------------------
set_mode() {
    if [ -n "$MODE" ]; then
        die "multiple modes specified ($MODE and $1); choose exactly one"
    fi
    MODE="$1"
}

if [ $# -eq 0 ]; then
    usage
    exit 2
fi

while [ $# -gt 0 ]; do
    case "$1" in
        --safe-mode)
            set_mode "safe-mode"
            shift
            ;;
        --restore-backup)
            set_mode "restore-backup"
            shift
            ;;
        --restore-efi)
            [ $# -ge 2 ] || die "--restore-efi requires an argument (e.g. disk0s1)"
            set_mode "restore-efi"
            EFI_DISK="$2"
            shift 2
            ;;
        --volume)
            [ $# -ge 2 ] || die "--volume requires a mount-point path"
            VOLUME="$2"
            shift 2
            ;;
        --backup-dir)
            [ $# -ge 2 ] || die "--backup-dir requires a directory path"
            BACKUP_DIR="$2"
            shift 2
            ;;
        --efi-backup-dir)
            [ $# -ge 2 ] || die "--efi-backup-dir requires a directory path"
            EFI_BACKUP_DIR="$2"
            shift 2
            ;;
        --dry-run)
            APPLY=0
            shift
            ;;
        --apply)
            APPLY=1
            shift
            ;;
        --verbose)
            VERBOSE=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            die "unknown argument: $1 (see --help)"
            ;;
    esac
done

[ -n "$MODE" ] || die "no mode specified (choose --safe-mode, --restore-backup, or --restore-efi <disk>)"

case "$MODE" in
    safe-mode)
        run_safe_mode
        ;;
    restore-backup)
        run_restore_backup
        ;;
    restore-efi)
        run_restore_efi
        ;;
    *)
        die "internal error: unhandled mode $MODE"
        ;;
esac
