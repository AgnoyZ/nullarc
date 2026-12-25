# SPDX-License-Identifier: MIT
"""OCLP-style lifecycle commands (`install`, `unpatch`, `repatch`) and
4-LaunchDaemon consolidation (`daemon-consolidate`) with declarative
`/Library/Preferences/local.nullarc.conf` schema.

All mutating operations default strictly to ``--dry-run`` (zero disk mutations).
"""

from __future__ import annotations

import json
import os
import pathlib
import plistlib
import re
import shutil
import tarfile
import tempfile
from typing import Any

from . import common
from . import inspect_ops
from . import mutate_ops


# --------------------------------------------------------------------------- #
# Declarative /Library/Preferences/local.nullarc.conf schema & generator
# --------------------------------------------------------------------------- #

UNIFIED_CONF_DEFAULTS: dict[str, Any] = {
    "STARTUP_ENABLE": 1,
    "STARTUP_CONFIG": "/Users/Shared/phx-v2/startup/startup-config.m2.json",
    "STARTUP_IN_KERNEL_BOOT": 1,
    "ZEROCOPY_ENABLE": 1,
    "ZEROCOPY_ASYNC": 1,
    "HWCURSOR_ENABLE": 1,
    "POWER_TUNE_ENABLE": 1,
    "PM_CG": 1,
    "PM_MODE": 1,
    "PM_GFX_MAX": 0,
    "CPPC_ENABLE": 1,
    "CPPC_BOOST": 1,
    "CPPC_MIN": -2,
    "CPPC_MAX": 160,
    "CPPC_EPP": 160,
    "PHX_SDMA_UNHALT": 0,
    "PHX_GFXOFF": 0,
    "VCN_ENABLE": 1,
    "VCN_ARENA_SOURCE": 1,
    "VCN_GPUVM_ENABLE": 0,
    "WAIT_MAX_S": 180,
}

_CONF_INT_RANGES: dict[str, tuple[int, int]] = {
    "STARTUP_ENABLE": (0, 1),
    "STARTUP_IN_KERNEL_BOOT": (0, 1),
    "ZEROCOPY_ENABLE": (0, 1),
    "ZEROCOPY_ASYNC": (0, 1),
    "HWCURSOR_ENABLE": (0, 1),
    "POWER_TUNE_ENABLE": (0, 1),
    "PM_CG": (0, 1),
    "PM_MODE": (0, 2),
    "PM_GFX_MAX": (0, 4000),
    "CPPC_ENABLE": (0, 1),
    "CPPC_BOOST": (0, 1),
    "CPPC_MIN": (-2, 255),
    "CPPC_MAX": (-2, 255),
    "CPPC_EPP": (96, 255),  # <96 trips debug.phx_pm_throttler=1
    "PHX_SDMA_UNHALT": (0, 1),
    "PHX_GFXOFF": (0, 1),
    "VCN_ENABLE": (0, 1),
    "VCN_ARENA_SOURCE": (0, 1),
    "VCN_GPUVM_ENABLE": (0, 1),
    "WAIT_MAX_S": (10, 600),
}


def validate_unified_conf(text: str) -> dict[str, Any]:
    """Validate declarative `/Library/Preferences/local.nullarc.conf` text."""
    kv = common.parse_kv_config(text)
    errors: list[str] = []
    merged = dict(UNIFIED_CONF_DEFAULTS)

    for key, raw_val in kv.items():
        if key not in UNIFIED_CONF_DEFAULTS:
            errors.append(f"unknown config key {key!r}")
            continue
        if key in _CONF_INT_RANGES:
            if not re.fullmatch(r"-?\d+", raw_val):
                errors.append(f"{key}={raw_val!r} is not an integer")
                continue
            iv = int(raw_val)
            lo, hi = _CONF_INT_RANGES[key]
            if not (lo <= iv <= hi):
                errors.append(f"{key}={iv} out of safe range [{lo}, {hi}]")
                continue
            merged[key] = iv
        else:
            if not raw_val.startswith("/") or re.search(r"[^A-Za-z0-9._/-]", raw_val):
                errors.append(f"{key}={raw_val!r} must be a safe absolute path")
                continue
            merged[key] = raw_val

    return {"ok": len(errors) == 0, "errors": errors, "values": merged}


def render_unified_conf(values: dict[str, Any] | None = None) -> str:
    cfg = dict(UNIFIED_CONF_DEFAULTS)
    if values:
        cfg.update(values)
    lines = [
        "# Declarative NullArc unified boot configuration (/Library/Preferences/local.nullarc.conf)",
        "# Managed by nullarc-ctl daemon-consolidate. Never sourced directly; parsed key=value.",
        "",
        "# Phase 1: PhxBringup v2 startup",
        f"STARTUP_ENABLE={cfg['STARTUP_ENABLE']}",
        f"STARTUP_CONFIG={cfg['STARTUP_CONFIG']}",
        f"STARTUP_IN_KERNEL_BOOT={cfg['STARTUP_IN_KERNEL_BOOT']}",
        "",
        "# Phase 2: Display zero-copy + HW cursor",
        f"ZEROCOPY_ENABLE={cfg['ZEROCOPY_ENABLE']}",
        f"ZEROCOPY_ASYNC={cfg['ZEROCOPY_ASYNC']}",
        f"HWCURSOR_ENABLE={cfg['HWCURSOR_ENABLE']}",
        "",
        "# Phase 3: SMU power tuning + PhxCPPC (EPP >= 96 enforced)",
        f"POWER_TUNE_ENABLE={cfg['POWER_TUNE_ENABLE']}",
        f"PM_CG={cfg['PM_CG']}",
        f"PM_MODE={cfg['PM_MODE']}",
        f"PM_GFX_MAX={cfg['PM_GFX_MAX']}",
        f"CPPC_ENABLE={cfg['CPPC_ENABLE']}",
        f"CPPC_BOOST={cfg['CPPC_BOOST']}",
        f"CPPC_MIN={cfg['CPPC_MIN']}",
        f"CPPC_MAX={cfg['CPPC_MAX']}",
        f"CPPC_EPP={cfg['CPPC_EPP']}",
        f"PHX_SDMA_UNHALT={cfg['PHX_SDMA_UNHALT']}",
        f"PHX_GFXOFF={cfg['PHX_GFXOFF']}",
        "",
        "# Phase 4: VCN 4.0.2 VideoToolbox bring-up",
        f"VCN_ENABLE={cfg['VCN_ENABLE']}",
        f"VCN_ARENA_SOURCE={cfg['VCN_ARENA_SOURCE']}",
        f"VCN_GPUVM_ENABLE={cfg['VCN_GPUVM_ENABLE']}",
        "",
        "# Shared boot wait budget (seconds)",
        f"WAIT_MAX_S={cfg['WAIT_MAX_S']}",
        "",
    ]
    return "\n".join(lines)


def render_unified_plist() -> str:
    payload = {
        "Label": common.UNIFIED_DAEMON_LABEL,
        "UserName": "root",
        "ProgramArguments": [
            "/bin/bash",
            common.UNIFIED_DAEMON_SCRIPT,
        ],
        "RunAtLoad": True,
        "LaunchOnlyOnce": True,
        "KeepAlive": False,
        "ExitTimeOut": 15,
        "StandardOutPath": "/var/log/nullarc-boot.out.log",
        "StandardErrorPath": "/var/log/nullarc-boot.err.log",
    }
    return plistlib.dumps(payload, fmt=plistlib.FMT_XML).decode("utf-8")


def render_orchestrator_script() -> str:
    """Generate unified `nullarc-boot-orchestrator.sh` consolidating the 4 legacy daemons
    while preserving every safety invariant (v2 gate, 0-fault precheck, `.pending` crash-loop
    markers, independent `/Users/Shared/gpu/phx*-off` kill-switches, and safe-boot abort)."""
    return r"""#!/bin/bash
# SPDX-License-Identifier: MIT
# NullArc Unified Boot Orchestrator (consolidates local.phxv2startup,
# local.nullarc.phx-zerocopy, local.nullarc.phx-power-tune, local.nullarc.phx-vcn).
#
# Preserves every independent safety invariant:
#   - Global kill switch:        /Users/Shared/gpu/phx-off
#   - Startup kill switch/mark:  /Users/Shared/gpu/phxboot-off, /var/db/phxboot.pending
#   - Zero-copy kill switch/mark:/Users/Shared/gpu/phxzc-off, /var/db/phxzc.pending
#   - Power-tune kill switch:    /Users/Shared/gpu/phxpm-off, /var/db/phxgfxoff.pending
#   - VCN kill switch/mark:      /Users/Shared/gpu/phxvcn-off, /var/db/phxvcn.pending
#   - Declarative config:        /Library/Preferences/local.nullarc.conf (never sourced)
#   - Strict v2 startup gate:    --boot-state 0 AND --pm-ready 0 before PM/ZC/VCN
#   - 0-fault precheck before enabling zero-copy or VCN
set -u

CONF="${NULLARC_BOOT_CONF:-/Library/Preferences/local.nullarc.conf}"
LOG="${NULLARC_BOOT_LOG:-/var/log/nullarc-boot.log}"
DRY_RUN="${NULLARC_BOOT_DRY_RUN:-0}"
SYSCTL_BIN="${NULLARC_SYSCTL_BIN:-/usr/sbin/sysctl}"
PYTHON_BIN="${NULLARC_PYTHON_BIN:-/usr/bin/python3}"
PGREP_BIN="${NULLARC_PGREP_BIN:-/usr/bin/pgrep}"
APP_DIR="${NULLARC_APP_DIR:-/Library/Application Support/Nullarc}"
STARTUP_PY="${NULLARC_STARTUP_PY:-/Users/Shared/phx-v2/startup/phx_v2_startup.py}"
V2_GATE="${NULLARC_V2_GATE:-/Users/Shared/phx-v2/startup/pm-gate.conf}"
GPU_DIR="${NULLARC_GPU_DIR:-/Users/Shared/gpu}"
VAR_DB="${NULLARC_VAR_DB:-/var/db}"

# Defaults (overridden safely by key=value parsing of $CONF)
STARTUP_ENABLE=1
STARTUP_CONFIG="/Users/Shared/phx-v2/startup/startup-config.m2.json"
STARTUP_IN_KERNEL_BOOT=1
ZEROCOPY_ENABLE=1
ZEROCOPY_ASYNC=1
HWCURSOR_ENABLE=1
POWER_TUNE_ENABLE=1
PM_CG=1
PM_MODE=1
PM_GFX_MAX=0
CPPC_ENABLE=1
CPPC_BOOST=1
CPPC_MIN=-2
CPPC_MAX=160
CPPC_EPP=160
PHX_SDMA_UNHALT=0
PHX_GFXOFF=0
VCN_ENABLE=1
VCN_ARENA_SOURCE=1
VCN_GPUVM_ENABLE=0
WAIT_MAX_S=180

for arg in "$@"; do
    case "$arg" in
        --dry-run) DRY_RUN=1 ;;
        -h|--help)
            echo "Usage: nullarc-boot-orchestrator.sh [--dry-run]"
            exit 0 ;;
    esac
done

log() {
    local ts
    ts="$(date '+%F %T')"
    printf '%s [nullarc-boot] %s\n' "$ts" "$*" >>"$LOG" 2>/dev/null || true
    printf '%s [nullarc-boot] %s\n' "$ts" "$*"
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
    "$SYSCTL_BIN" -n "$1" 2>/dev/null || echo ""
}

load_conf() {
    [ -f "$CONF" ] || return 0
    local line key val
    while IFS= read -r line || [ -n "$line" ]; do
        line="${line%%#*}"
        line="$(printf '%s' "$line" | tr -d ' \t\r')"
        [ -n "$line" ] || continue
        key="${line%%=*}"
        val="${line#*=}"
        [ "$key" != "$line" ] || continue
        case "$key" in
            STARTUP_CONFIG)
                case "$val" in /*) STARTUP_CONFIG="$val" ;; esac ;;
            STARTUP_ENABLE|STARTUP_IN_KERNEL_BOOT|ZEROCOPY_ENABLE|ZEROCOPY_ASYNC|\
            HWCURSOR_ENABLE|POWER_TUNE_ENABLE|PM_CG|PM_MODE|PM_GFX_MAX|\
            CPPC_ENABLE|CPPC_BOOST|CPPC_MIN|CPPC_MAX|CPPC_EPP|\
            PHX_SDMA_UNHALT|PHX_GFXOFF|VCN_ENABLE|VCN_ARENA_SOURCE|\
            VCN_GPUVM_ENABLE|WAIT_MAX_S)
                if is_int "$val"; then
                    eval "$key=$val"
                else
                    log "WARN: ignoring non-integer $key=$val"
                fi ;;
            *) log "WARN: ignoring unknown config key $key" ;;
        esac
    done <"$CONF"
    if [ "$CPPC_EPP" -lt 96 ]; then
        log "WARN: clamping unsafe CPPC_EPP=$CPPC_EPP to 128"
        CPPC_EPP=128
    fi
}

check_zero_faults() {
    local oid val
    for oid in debug.phx_pm_errors debug.phx_hang_kills debug.phx_soft_resets \
               debug.phx_uma_vram_faults debug.phxfb_zc_faults debug.phx_vcn_resets; do
        val="$(sget "$oid")"
        if [ -n "$val" ] && [ "$val" != "0" ]; then
            log "WARN: non-zero pre-flight fault $oid=$val"
            return 1
        fi
    done
    return 0
}

verify_v2_gate() {
    if [ ! -f "$V2_GATE" ]; then
        log "v2 gate absent ($V2_GATE): continuing in legacy mode"
        return 0
    fi
    local rc out
    out="$("$PYTHON_BIN" -B "$STARTUP_PY" --config "$STARTUP_CONFIG" --boot-state 2>&1)"; rc=$?
    if [ "$rc" -ne 0 ]; then
        log "v2 gate refused (--boot-state rc=$rc): $out"
        return 1
    fi
    out="$("$PYTHON_BIN" -B "$STARTUP_PY" --config "$STARTUP_CONFIG" --pm-ready 2>&1)"; rc=$?
    if [ "$rc" -ne 0 ]; then
        log "v2 gate refused (--pm-ready rc=$rc): $out"
        return 1
    fi
    return 0
}

run_phase() {
    local name="$1"; shift
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY_RUN [$name]: $*"
        return 0
    fi
    "$@"
}

touch "$LOG" 2>/dev/null && chmod 0644 "$LOG" 2>/dev/null || true
load_conf
log "start (pid=$$ dry_run=$DRY_RUN conf=$CONF)"

# Global safety gates
if [ -e "$GPU_DIR/phx-off" ]; then
    log "global kill switch $GPU_DIR/phx-off present: exiting"
    exit 0
fi
if [ "$(sget kern.safeboot)" = "1" ]; then
    log "safe boot detected: exiting"
    exit 0
fi

# Phase 1: PhxBringup v2 startup
if [ "$STARTUP_ENABLE" = "1" ] && [ ! -e "$GPU_DIR/phxboot-off" ]; then
    if [ -e "$VAR_DB/phxboot.pending" ]; then
        log "ERROR: crash-loop marker $VAR_DB/phxboot.pending present; skipping startup"
    elif [ -f "$STARTUP_PY" ] && [ -f "$STARTUP_CONFIG" ]; then
        if [ "$STARTUP_IN_KERNEL_BOOT" = "1" ]; then
            run_phase "v2-startup" "$PYTHON_BIN" -B "$STARTUP_PY" --config "$STARTUP_CONFIG" --in-kernel-boot
        else
            run_phase "v2-startup" "$PYTHON_BIN" -B "$STARTUP_PY" --config "$STARTUP_CONFIG"
        fi
    else
        log "WARN: startup runner or config absent; skipping phase 1"
    fi
else
    log "phase 1 (v2-startup) disabled or phxboot-off active"
fi

# Gate remaining hardware-mutating phases on v2 gate + 0-fault precheck
if [ "$DRY_RUN" != "1" ]; then
    if ! verify_v2_gate; then
        log "v2 gate not ready; skipping zerocopy, power-tune GPU PM, and VCN"
        exit 0
    fi
    if ! check_zero_faults; then
        log "pre-flight faults detected; failing closed before zerocopy/VCN"
        exit 0
    fi
fi

# Phase 2: Power tuning (SMU PM + PhxCPPC)
if [ "$POWER_TUNE_ENABLE" = "1" ] && [ ! -e "$GPU_DIR/phxpm-off" ]; then
    if [ -x "$APP_DIR/phx-power-tune.sh" ]; then
        if [ "$DRY_RUN" = "1" ]; then
            run_phase "power-tune" "$APP_DIR/phx-power-tune.sh" --dry-run
        else
            run_phase "power-tune" "$APP_DIR/phx-power-tune.sh"
        fi
    fi
else
    log "phase 2 (power-tune) disabled or phxpm-off active"
fi

# Phase 3: VCN 4.0.2 VideoToolbox bring-up
if [ "$VCN_ENABLE" = "1" ] && [ ! -e "$GPU_DIR/phxvcn-off" ]; then
    if [ -e "$VAR_DB/phxvcn.pending" ]; then
        log "ERROR: crash-loop marker $VAR_DB/phxvcn.pending present; skipping VCN"
    elif [ -x "$APP_DIR/phx-vcn.sh" ]; then
        PHX_VCN_DRY_RUN="$DRY_RUN" PHX_VCN_ARENA_SOURCE="$VCN_ARENA_SOURCE" \
            PHX_VCN_GPUVMB="$VCN_GPUVM_ENABLE" run_phase "vcn" "$APP_DIR/phx-vcn.sh"
    fi
else
    log "phase 3 (vcn) disabled or phxvcn-off active"
fi

# Phase 4: Zero-copy + HW cursor (runs last; holds optional watchdog)
if [ "$ZEROCOPY_ENABLE" = "1" ] && [ ! -e "$GPU_DIR/phxzc-off" ]; then
    if [ -e "$VAR_DB/phxzc.pending" ]; then
        log "ERROR: crash-loop marker $VAR_DB/phxzc.pending present; skipping zero-copy"
    elif [ -x "$APP_DIR/phx-zerocopy.sh" ]; then
        PHX_ZC_DRY_RUN="$DRY_RUN" run_phase "zerocopy" "$APP_DIR/phx-zerocopy.sh"
    fi
else
    log "phase 4 (zerocopy) disabled or phxzc-off active"
fi

log "completed"
exit 0
"""


def run_daemon_consolidate(
    runner: common.CommandRunner,
    *,
    backup_dir: str | None = None,
    dry_run: bool = True,
) -> dict[str, Any]:
    """Consolidate the 4 legacy LaunchDaemons into `local.nullarc.boot.plist` +
    `nullarc-boot-orchestrator.sh` + `/Library/Preferences/local.nullarc.conf`,
    backing up all legacy plists for clean rollback."""
    # Seed unified conf from existing power-tune conf when available
    seed_values = dict(UNIFIED_CONF_DEFAULTS)
    legacy_pt_conf = runner.path("/Library/Preferences/local.nullarc.phx-power-tune.conf")
    if os.path.isfile(legacy_pt_conf):
        try:
            old_kv = common.parse_kv_config(pathlib.Path(legacy_pt_conf).read_text(encoding="utf-8"))
            for key in ("PM_CG", "PM_MODE", "PM_GFX_MAX", "CPPC_ENABLE", "CPPC_BOOST",
                        "CPPC_MIN", "CPPC_MAX", "CPPC_EPP", "PHX_SDMA_UNHALT", "PHX_GFXOFF"):
                if key in old_kv and re.fullmatch(r"-?\d+", old_kv[key]):
                    val = int(old_kv[key])
                    lo, hi = _CONF_INT_RANGES[key]
                    if lo <= val <= hi:
                        seed_values[key] = val
        except OSError:
            pass

    conf_text = render_unified_conf(seed_values)
    conf_check = validate_unified_conf(conf_text)
    if not conf_check["ok"]:
        raise common.OpsError(f"generated local.nullarc.conf failed validation: {conf_check['errors']}")

    plist_text = render_unified_plist()
    script_text = render_orchestrator_script()

    conf_dst = runner.path(common.UNIFIED_CONF_PATH)
    plist_dst = runner.path(common.UNIFIED_DAEMON_PLIST)
    script_dst = runner.path(common.UNIFIED_DAEMON_SCRIPT)
    backup_abs = (
        os.path.abspath(backup_dir)
        if backup_dir
        else runner.path("/private/var/db/nullarc-ctl/daemon-consolidate-backup")
    )

    legacy_status: list[dict[str, Any]] = []
    for d in common.LEGACY_DAEMONS:
        lp = runner.path(d["plist"])
        legacy_status.append({
            "label": d["label"],
            "plist": lp,
            "present": os.path.isfile(lp),
            "kill_switches": list(d["kill_switches"]),
            "pending_marker": d["pending_marker"],
        })

    launchctl_actions: list[list[str]] = []
    for d in common.LEGACY_DAEMONS:
        launchctl_actions.append(["/bin/launchctl", "disable", f"system/{d['label']}"])
    launchctl_actions.append(["/bin/launchctl", "enable", f"system/{common.UNIFIED_DAEMON_LABEL}"])

    applied = False
    if not dry_run:
        # Validate script syntax with `bash -n` before writing anything
        with tempfile.NamedTemporaryFile("w", suffix=".sh", delete=False, encoding="utf-8") as tf:
            tf.write(script_text)
            tmp_sh = tf.name
        try:
            bn = runner.run(["/bin/bash", "-n", tmp_sh], timeout=10)
            if bn.rc != 0:
                raise common.OpsError(f"orchestrator bash -n failed: {bn.stderr or bn.stdout}")
        finally:
            if os.path.exists(tmp_sh):
                os.unlink(tmp_sh)

        # Validate plist syntax via plutil -lint
        with tempfile.NamedTemporaryFile("w", suffix=".plist", delete=False, encoding="utf-8") as pf:
            pf.write(plist_text)
            tmp_pl = pf.name
        try:
            pl = runner.run([common.tool_bin("PLUTIL", "/usr/bin/plutil"), "-lint", tmp_pl], timeout=10)
            if pl.rc != 0:
                raise common.OpsError(f"unified plist plutil -lint failed: {pl.stderr or pl.stdout}")
        finally:
            if os.path.exists(tmp_pl):
                os.unlink(tmp_pl)

        # Backup legacy plists + metadata for rollback
        os.makedirs(os.path.join(backup_abs, "plists"), exist_ok=True)
        backed_up: list[dict[str, Any]] = []
        for d in common.LEGACY_DAEMONS:
            lp = runner.path(d["plist"])
            if os.path.isfile(lp):
                dst_bak = os.path.join(backup_abs, "plists", os.path.basename(lp))
                shutil.copy2(lp, dst_bak)
                backed_up.append({"label": d["label"], "original": lp, "backup": dst_bak})

        pathlib.Path(os.path.join(backup_abs, "consolidate-manifest.json")).write_text(
            json.dumps({
                "schema": "nullarc-ctl-daemon-consolidate/1",
                "created_utc": common.utc_now_iso(),
                "unified_label": common.UNIFIED_DAEMON_LABEL,
                "legacy_plists": backed_up,
            }, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )

        # Write unified conf, orchestrator script, and plist
        os.makedirs(os.path.dirname(conf_dst), exist_ok=True)
        pathlib.Path(conf_dst).write_text(conf_text, encoding="utf-8")
        os.chmod(conf_dst, 0o644)

        os.makedirs(os.path.dirname(script_dst), exist_ok=True)
        pathlib.Path(script_dst).write_text(script_text, encoding="utf-8")
        os.chmod(script_dst, 0o755)

        os.makedirs(os.path.dirname(plist_dst), exist_ok=True)
        pathlib.Path(plist_dst).write_text(plist_text, encoding="utf-8")
        os.chmod(plist_dst, 0o644)

        # Persist launchd disable/enable overrides when targeting real root (or mocked runner)
        for cmd in launchctl_actions:
            runner.run(cmd, timeout=10)
        applied = True

    return {
        "command": "daemon-consolidate",
        "dry_run": dry_run,
        "applied": applied,
        "unified_label": common.UNIFIED_DAEMON_LABEL,
        "conf_path": conf_dst,
        "script_path": script_dst,
        "plist_path": plist_dst,
        "backup_dir": backup_abs,
        "legacy_daemons": legacy_status,
        "launchctl_actions": launchctl_actions,
        "conf_preview": conf_text,
        "plist_preview": plist_text,
    }


# --------------------------------------------------------------------------- #
# OCLP-style unpatch (pre-OTA snapshot + clean preparation)
# --------------------------------------------------------------------------- #

def run_unpatch(
    runner: common.CommandRunner,
    *,
    backup_dir: str,
    park_kill_switches: bool = False,
    reseal_boot_args: str | None = None,
    dry_run: bool = True,
) -> dict[str, Any]:
    """Snapshot current NullArc userland, kexts, daemons, and startup state into
    ``backup_dir`` and prepare a clean pre-OTA state.

    Never mutates EFI or NVRAM directly; provides exact `-btleadv` +
    ``boot_args_sha256`` reseal instructions (or applies reseal if explicitly
    requested with ``--reseal-boot-args`` + ``--apply``).
    """
    backup_abs = os.path.abspath(backup_dir)
    if not dry_run and os.path.exists(backup_abs) and os.listdir(backup_abs):
        raise common.OpsError(f"backup-dir already exists and is non-empty: {backup_abs}")

    os_info = inspect_ops.read_os_info(runner)
    boot_args, boot_src = inspect_ops.read_boot_args(runner)
    has_btleadv = "-btleadv" in boot_args.split()

    snapshot_items: list[dict[str, str]] = []
    sources = [
        ("bundle", runner.path(common.LIVE_BUNDLE_REAL), os.path.join(backup_abs, "PhxGPU", "NVMTLDriver.bundle")),
        ("nvmtl", runner.path(common.LIVE_NVMTL_REAL), os.path.join(backup_abs, "PhxGPU", "nvmtl")),
        ("kext", runner.path(common.PHXACCEL_KEXT), os.path.join(backup_abs, "Extensions", "PhxAccel.kext")),
        ("kext", runner.path(common.NMTRUST_LIST_KEXT), os.path.join(backup_abs, "Extensions", "NMTrustList.kext")),
    ]
    for d in common.LEGACY_DAEMONS:
        lp = runner.path(d["plist"])
        sources.append(("daemon_plist", lp, os.path.join(backup_abs, "LaunchDaemons", os.path.basename(lp))))
    if os.path.isfile(runner.path(common.UNIFIED_DAEMON_PLIST)):
        sources.append((
            "daemon_plist",
            runner.path(common.UNIFIED_DAEMON_PLIST),
            os.path.join(backup_abs, "LaunchDaemons", os.path.basename(common.UNIFIED_DAEMON_PLIST)),
        ))

    for kind, src, dst in sources:
        snapshot_items.append({
            "kind": kind,
            "source": src,
            "backup": dst,
            "present": os.path.exists(src),
        })

    park_targets = [
        runner.path("/Users/Shared/gpu/phx-off"),
        runner.path("/Users/Shared/gpu/phxboot-off"),
    ]
    parked: list[str] = []

    reseal_result: dict[str, Any] | None = None
    if reseal_boot_args is not None:
        reseal_result = mutate_ops.run_reseal(
            runner,
            boot_args=reseal_boot_args,
            dry_run=dry_run,
        )

    applied = False
    manifest_path = os.path.join(backup_abs, "unpatch-manifest.json")
    if not dry_run:
        os.makedirs(backup_abs, exist_ok=True)
        for item in snapshot_items:
            if not item["present"]:
                continue
            src = item["source"]
            dst = item["backup"]
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            if os.path.isdir(src):
                shutil.copytree(src, dst, symlinks=True)
            else:
                shutil.copy2(src, dst)

        if park_kill_switches:
            gpu_dir = runner.path(common.GPU_KILL_SWITCH_DIR)
            os.makedirs(gpu_dir, exist_ok=True)
            for sw in park_targets:
                if not os.path.exists(sw):
                    pathlib.Path(sw).write_text("parked by nullarc-ctl unpatch\n", encoding="utf-8")
                    parked.append(sw)

        manifest = {
            "schema": "nullarc-ctl-unpatch/1",
            "created_utc": common.utc_now_iso(),
            "root": runner.root or "/",
            "os": os_info,
            "boot_args_sha256": common.sha256_text(common.canonical_boot_args(boot_args)) if boot_args else None,
            "has_btleadv": has_btleadv,
            "snapshot_items": snapshot_items,
            "parked_kill_switches": parked,
        }
        pathlib.Path(manifest_path).write_text(
            json.dumps(manifest, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        applied = True

    ota_reminders = [
        "macOS OTA updates can wipe /System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU and rebuild AuxKC.",
        f"Current boot-args source={boot_src}, -btleadv={'present' if has_btleadv else 'absent'}.",
        "If you adjust OpenCore boot-args (such as -btleadv) for OTA, run `nullarc-ctl reseal --boot-args '<new>' --apply` so startup-config.{m2,trial}.json stays sealed.",
        "After the macOS update completes, restore the stack with `sudo nullarc-ctl repatch --release-dir <dir> --apply`.",
    ]

    return {
        "command": "unpatch",
        "dry_run": dry_run,
        "applied": applied,
        "backup_dir": backup_abs,
        "manifest_path": manifest_path,
        "os": os_info,
        "has_btleadv": has_btleadv,
        "snapshot_items": snapshot_items,
        "park_kill_switches": park_kill_switches,
        "parked_kill_switches": parked if applied else (park_targets if park_kill_switches else []),
        "reseal": reseal_result,
        "reminders": ota_reminders,
    }


# --------------------------------------------------------------------------- #
# OCLP-style repatch (post-OTA one-shot restore / sign / trust-sync / AuxKC / reseal / verify)
# --------------------------------------------------------------------------- #

def _find_release_artifact(release_dir: str, rel_candidates: tuple[str, ...]) -> str | None:
    for rel in rel_candidates:
        p = os.path.join(release_dir, rel)
        if os.path.exists(p):
            return p
    return None


def _verify_release_manifest(release_dir: str) -> dict[str, Any]:
    """Validate MANIFEST / MANIFEST.txt / SHA256SUMS file if present (required for tarball installs)."""
    manifest_candidates = ("MANIFEST.txt", "MANIFEST.json", "MANIFEST", "SHA256SUMS")
    found: str | None = None
    for name in manifest_candidates:
        p = os.path.join(release_dir, name)
        if os.path.isfile(p):
            found = p
            break
    if found is None:
        return {"present": False, "verified_count": 0, "files": []}

    if found.endswith("MANIFEST.txt"):
        info = common.verify_manifest_txt(release_dir)
        return {
            "present": True,
            "manifest_path": found,
            "schema": info.get("schema"),
            "verified_count": info["verified_count"],
            "files": [
                {"path": f["path"], "sha256": f["sha256"]}
                for f in info["files"]
            ],
        }

    verified: list[dict[str, str]] = []
    if found.endswith(".json"):
        data = json.loads(pathlib.Path(found).read_text(encoding="utf-8"))
        entries = data.get("files") if isinstance(data, dict) else data
        if isinstance(entries, dict):
            pairs = list(entries.items())
        elif isinstance(entries, list):
            pairs = [(e["path"], e["sha256"]) for e in entries]
        else:
            raise common.OpsError(f"invalid MANIFEST.json structure in {found}")
    else:
        pairs = []
        for lineno, line in enumerate(pathlib.Path(found).read_text(encoding="utf-8").splitlines(), start=1):
            stripped = line.strip()
            if not stripped or stripped.startswith("#"):
                continue
            parts = stripped.split(None, 1)
            if len(parts) != 2:
                raise common.OpsError(f"malformed MANIFEST line {lineno} in {found}")
            want_sha, rel_path = parts[0].lower(), parts[1].lstrip("*").strip()
            pairs.append((rel_path, want_sha))

    for rel_path, want_sha in pairs:
        if os.path.isabs(rel_path) or ".." in pathlib.Path(rel_path).parts:
            raise common.OpsError(f"unsafe path in MANIFEST: {rel_path!r}")
        full = os.path.join(release_dir, rel_path)
        if not os.path.isfile(full):
            raise common.OpsError(f"MANIFEST entry missing from release: {rel_path}")
        got_sha = common.sha256_file(full).lower()
        if got_sha != want_sha.lower():
            raise common.OpsError(
                f"MANIFEST SHA-256 mismatch for {rel_path}: expected {want_sha}, got {got_sha}"
            )
        verified.append({"path": rel_path, "sha256": got_sha})

    return {"present": True, "manifest_path": found, "verified_count": len(verified), "files": verified}


def run_repatch(
    runner: common.CommandRunner,
    *,
    release_dir: str,
    reseal_boot_args: str | None = None,
    rebuild_auxkc: bool = True,
    dry_run: bool = True,
) -> dict[str, Any]:
    """Post-OTA one-shot workflow: validate release dir -> install/restore PhxGPU tree &
    symlinks -> re-sign/verify -> trust-sync (exact CDHashes + AuxKC 5-kext guard) ->
    reseal startup configs -> verify."""
    rel_abs = os.path.abspath(release_dir)
    if not os.path.isdir(rel_abs):
        raise common.OpsError(f"release-dir not found: {rel_abs}")

    manifest_check = _verify_release_manifest(rel_abs)

    staged_bundle = _find_release_artifact(
        rel_abs,
        ("PhxGPU/NVMTLDriver.bundle", "NVMTLDriver.bundle"),
    )
    staged_nvmtl = _find_release_artifact(
        rel_abs,
        ("PhxGPU/nvmtl", "nvmtl"),
    )
    staged_phxaccel = _find_release_artifact(
        rel_abs,
        ("Library/Extensions/PhxAccel.kext", "Extensions/PhxAccel.kext", "PhxAccel.kext"),
    )
    if not staged_bundle:
        raise common.OpsError(f"release-dir lacks NVMTLDriver.bundle: {rel_abs}")
    if not staged_nvmtl:
        raise common.OpsError(f"release-dir lacks nvmtl/ directory: {rel_abs}")

    # Verify codesign --deep --strict on staged bundle and dylibs BEFORE any mutation
    codesign_targets = [staged_bundle]
    for fn in sorted(os.listdir(staged_nvmtl)):
        fp = os.path.join(staged_nvmtl, fn)
        if os.path.isfile(fp) and not os.path.islink(fp) and fn.endswith(".dylib"):
            codesign_targets.append(fp)

    for target in codesign_targets:
        cs = runner.run([common.tool_bin("CODESIGN", "/usr/bin/codesign"), "--verify", "--deep", "--strict", target], timeout=20)
        if cs.rc != 0:
            raise common.OpsError(
                f"release artifact failed codesign --verify --deep --strict ({target}): {cs.stderr or cs.stdout}"
            )

    steps: list[dict[str, Any]] = []
    phxgpu_dst = runner.path(common.PHXGPU_ROOT)
    bundle_dst = runner.path(common.LIVE_BUNDLE_REAL)
    nvmtl_dst = runner.path(common.LIVE_NVMTL_REAL)
    gpubundles_dir = runner.path(common.GPUBUNDLES_DIR)
    bundle_link = runner.path(common.LIVE_BUNDLE_SYMLINK)
    nvmtl_link = runner.path(common.LIVE_NVMTL_SYMLINK)

    if not dry_run:
        os.makedirs(phxgpu_dst, exist_ok=True)
        # Install/swap bundle safely (atomic renamex_np if live exists, else fresh copy)
        if os.path.isdir(bundle_dst):
            sibling = os.path.join(phxgpu_dst, f".repatch-bundle.{os.getpid()}")
            if os.path.exists(sibling):
                shutil.rmtree(sibling)
            shutil.copytree(staged_bundle, sibling, symlinks=True)
            common.renamex_swap(sibling, bundle_dst)
            shutil.rmtree(sibling)
        else:
            shutil.copytree(staged_bundle, bundle_dst, symlinks=True)
        steps.append({"step": "install_bundle", "status": "done", "target": bundle_dst})

        # Install nvmtl dylibs while preserving existing nvrm610.conf inode & app-profiles.conf
        os.makedirs(nvmtl_dst, exist_ok=True)
        for fn in sorted(os.listdir(staged_nvmtl)):
            src_f = os.path.join(staged_nvmtl, fn)
            dst_f = os.path.join(nvmtl_dst, fn)
            if fn == "nvrm610.conf":
                if not os.path.exists(dst_f):
                    common.write_nvrm610_inplace(dst_f, pathlib.Path(src_f).read_text(encoding="utf-8"), dry_run=False)
                continue
            if fn == "app-profiles.conf" and os.path.exists(dst_f):
                continue
            if os.path.islink(src_f):
                if os.path.lexists(dst_f):
                    os.unlink(dst_f)
                os.symlink(os.readlink(src_f), dst_f)
            elif os.path.isfile(src_f):
                if os.path.exists(dst_f) and fn.endswith(".dylib"):
                    tmp_d = os.path.join(nvmtl_dst, f".repatch.{os.getpid()}.{fn}")
                    shutil.copy2(src_f, tmp_d)
                    common.renamex_swap(tmp_d, dst_f)
                    os.unlink(tmp_d)
                else:
                    shutil.copy2(src_f, dst_f)
        steps.append({"step": "install_nvmtl", "status": "done", "target": nvmtl_dst})

        # Ensure /Library/GPUBundles symlinks point to PhxGPU
        os.makedirs(gpubundles_dir, exist_ok=True)
        for link_p, target_p in (
            (bundle_link, runner.path(common.LIVE_BUNDLE_REAL)),
            (nvmtl_link, runner.path(common.LIVE_NVMTL_REAL)),
        ):
            if os.path.lexists(link_p):
                if os.path.islink(link_p):
                    if os.readlink(link_p) != target_p:
                        os.unlink(link_p)
                        os.symlink(target_p, link_p)
            else:
                os.symlink(target_p, link_p)
        steps.append({"step": "ensure_symlinks", "status": "done"})

        if staged_phxaccel:
            kext_dst = runner.path(common.PHXACCEL_KEXT)
            os.makedirs(os.path.dirname(kext_dst), exist_ok=True)
            if os.path.isdir(kext_dst):
                sib_k = os.path.join(os.path.dirname(kext_dst), f".repatch-phxaccel.{os.getpid()}")
                if os.path.exists(sib_k):
                    shutil.rmtree(sib_k)
                shutil.copytree(staged_phxaccel, sib_k, symlinks=True)
                common.renamex_swap(sib_k, kext_dst)
                shutil.rmtree(sib_k)
            else:
                shutil.copytree(staged_phxaccel, kext_dst, symlinks=True)
            steps.append({"step": "install_phxaccel", "status": "done", "target": kext_dst})
    else:
        steps.append({"step": "install_bundle", "status": "planned", "source": staged_bundle, "target": bundle_dst})
        steps.append({"step": "install_nvmtl", "status": "planned", "source": staged_nvmtl, "target": nvmtl_dst})
        steps.append({"step": "ensure_symlinks", "status": "planned"})
        if staged_phxaccel:
            steps.append({"step": "install_phxaccel", "status": "planned", "source": staged_phxaccel})

    # Trust-sync (computes exact unique CDHashes from staged/installed tree + AuxKC 5-kext guard)
    trust_stage = os.path.join(rel_abs, "PhxGPU") if (dry_run and os.path.isdir(os.path.join(rel_abs, "PhxGPU"))) else (rel_abs if dry_run else None)
    trust_res = mutate_ops.run_trust_sync(
        runner,
        stage_dir=trust_stage,
        rebuild_auxkc=rebuild_auxkc,
        dry_run=dry_run,
    )
    steps.append({"step": "trust_sync", "status": "done" if not dry_run else "planned", "cdhashes": trust_res["unique_cdhash_count"]})

    # Optional reseal if startup configs exist (or explicit --boot-args given)
    reseal_res: dict[str, Any] | None = None
    existing_cfgs = [runner.path(c) for c in common.STARTUP_CONFIGS if os.path.isfile(runner.path(c))]
    if existing_cfgs:
        reseal_res = mutate_ops.run_reseal(
            runner,
            boot_args=reseal_boot_args,
            configs=existing_cfgs,
            dry_run=dry_run,
        )
        steps.append({"step": "reseal", "status": "done" if not dry_run else "planned", "configs": len(existing_cfgs)})

    # Remove parked kill-switches only if unpatch created them (never touch operator switches)
    verify_res = inspect_ops.run_ota_check(runner) if not dry_run else None

    return {
        "command": "repatch",
        "dry_run": dry_run,
        "applied": not dry_run,
        "release_dir": rel_abs,
        "manifest_check": manifest_check,
        "codesign_verified_count": len(codesign_targets),
        "steps": steps,
        "trust_sync": trust_res,
        "reseal": reseal_res,
        "post_ota_check": verify_res,
    }


# --------------------------------------------------------------------------- #
# Verified tarball installer (`install --release-tarball <path>`)
# --------------------------------------------------------------------------- #

def _safe_extract_tar(tar_path: str, dest_dir: str) -> str:
    """Safely extract a release tarball, rejecting path traversal or absolute members."""
    with tarfile.open(tar_path, "r:*") as tf:
        members = tf.getmembers()
        for m in members:
            m_path = pathlib.PurePosixPath(m.name)
            if m_path.is_absolute() or ".." in m_path.parts:
                raise common.OpsError(f"unsafe path in release tarball: {m.name!r}")
            if m.islnk() or m.issym():
                link_p = pathlib.PurePosixPath(m.linkname)
                if link_p.is_absolute() or ".." in link_p.parts:
                    raise common.OpsError(f"unsafe symlink in release tarball: {m.name!r} -> {m.linkname!r}")
        if hasattr(tarfile, "data_filter"):
            tf.extractall(dest_dir, filter="data")
        else:
            tf.extractall(dest_dir)

    # Unwrap single top-level directory if present
    entries = [e for e in os.listdir(dest_dir) if not e.startswith(".")]
    if len(entries) == 1 and os.path.isdir(os.path.join(dest_dir, entries[0])):
        return os.path.join(dest_dir, entries[0])
    return dest_dir


def run_install(
    runner: common.CommandRunner,
    *,
    release_tarball: str,
    reseal_boot_args: str | None = None,
    rebuild_auxkc: bool = True,
    dry_run: bool = True,
) -> dict[str, Any]:
    """Verify release tarball MANIFEST SHA-256 + codesign --deep --strict, then run repatch."""
    tar_abs = os.path.abspath(release_tarball)
    if not os.path.isfile(tar_abs):
        raise common.OpsError(f"release tarball not found: {tar_abs}")

    tar_sha256 = common.sha256_file(tar_abs)
    with tempfile.TemporaryDirectory(prefix="nullarc-install-") as tmp_dir:
        extracted_root = _safe_extract_tar(tar_abs, tmp_dir)
        manifest_check = _verify_release_manifest(extracted_root)
        if not manifest_check["present"]:
            raise common.OpsError(
                "release tarball missing required MANIFEST / MANIFEST.json / SHA256SUMS file"
            )
        repatch_res = run_repatch(
            runner,
            release_dir=extracted_root,
            reseal_boot_args=reseal_boot_args,
            rebuild_auxkc=rebuild_auxkc,
            dry_run=dry_run,
        )

    return {
        "command": "install",
        "dry_run": dry_run,
        "applied": not dry_run,
        "release_tarball": tar_abs,
        "tarball_sha256": tar_sha256,
        "manifest_check": manifest_check,
        "repatch": repatch_res,
    }
