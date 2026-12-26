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
    transaction: Any | None = None,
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

        # Write unified conf, orchestrator script, and plist.
        if transaction is not None:
            transaction.install_file(
                conf_dst, data=conf_text.encode("utf-8"), mode=0o644,
                step="daemon_consolidate",
            )
            transaction.install_file(
                script_dst, data=script_text.encode("utf-8"), mode=0o755,
                step="daemon_consolidate",
            )
            transaction.install_file(
                plist_dst, data=plist_text.encode("utf-8"), mode=0o644,
                step="daemon_consolidate",
            )
        else:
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


def _plan_nvmtl_ops(staged_nvmtl: str, nvmtl_dst: str) -> list[dict[str, Any]]:
    ops: list[dict[str, Any]] = []
    for fn in sorted(os.listdir(staged_nvmtl)):
        src_f = os.path.join(staged_nvmtl, fn)
        dst_f = os.path.join(nvmtl_dst, fn)
        if fn == "nvrm610.conf":
            if os.path.exists(dst_f):
                ops.append({
                    "kind": "preserve",
                    "name": fn,
                    "src": src_f,
                    "dst": dst_f,
                    "reason": "existing nvrm610.conf is preserved in place",
                })
            else:
                ops.append({
                    "kind": "nvrm_inplace_create",
                    "name": fn,
                    "src": src_f,
                    "dst": dst_f,
                })
            continue
        if fn == "app-profiles.conf" and os.path.exists(dst_f):
            ops.append({
                "kind": "preserve",
                "name": fn,
                "src": src_f,
                "dst": dst_f,
                "reason": "existing app-profiles.conf is preserved",
            })
            continue
        if os.path.islink(src_f):
            ops.append({
                "kind": "symlink",
                "name": fn,
                "src": src_f,
                "dst": dst_f,
                "target": os.readlink(src_f),
            })
        elif os.path.isfile(src_f):
            ops.append({
                "kind": "file",
                "name": fn,
                "src": src_f,
                "dst": dst_f,
                "dylib": fn.endswith(".dylib"),
            })
        elif os.path.isdir(src_f):
            ops.append({
                "kind": "preserve",
                "name": fn,
                "src": src_f,
                "dst": dst_f,
                "reason": "staged directory not copied over existing nvmtl state",
            })
    return ops


def plan_repatch(
    runner: common.CommandRunner,
    *,
    release_dir: str,
    reseal_boot_args: str | None = None,
    rebuild_auxkc: bool = True,
    staged_phxaccel_kext: str | None = None,
) -> dict[str, Any]:
    """Read-only full preflight plan for a repatch/setup system install.

    All release integrity, signature, trust-list, 5-kext guard, kmutil argv,
    symlink, config and reseal prerequisites are validated here before the
    transaction is allowed to make its first live change.
    """
    rel_abs = os.path.abspath(release_dir)
    if not os.path.isdir(rel_abs):
        raise common.OpsError(f"release-dir not found: {rel_abs}")

    manifest_check = _verify_release_manifest(rel_abs)
    staged_bundle = _find_release_artifact(
        rel_abs, ("PhxGPU/NVMTLDriver.bundle", "NVMTLDriver.bundle")
    )
    staged_nvmtl = _find_release_artifact(rel_abs, ("PhxGPU/nvmtl", "nvmtl"))
    if staged_phxaccel_kext is None:
        staged_phxaccel = _find_release_artifact(
            rel_abs,
            ("Library/Extensions/PhxAccel.kext", "Extensions/PhxAccel.kext", "PhxAccel.kext"),
        )
    else:
        staged_phxaccel = staged_phxaccel_kext
    if not staged_bundle:
        raise common.OpsError(f"release-dir lacks NVMTLDriver.bundle: {rel_abs}")
    if not staged_nvmtl:
        raise common.OpsError(f"release-dir lacks nvmtl/ directory: {rel_abs}")

    codesign = common.tool_bin("CODESIGN", "/usr/bin/codesign")
    codesign_targets = [staged_bundle]
    for fn in sorted(os.listdir(staged_nvmtl)):
        fp = os.path.join(staged_nvmtl, fn)
        if os.path.isfile(fp) and not os.path.islink(fp) and fn.endswith(".dylib"):
            codesign_targets.append(fp)
    if staged_phxaccel:
        codesign_targets.append(staged_phxaccel)
    for target in codesign_targets:
        cs = runner.run(
            [codesign, "--verify", "--deep", "--strict", target], timeout=20
        )
        if cs.rc != 0:
            raise common.OpsError(
                f"release artifact failed codesign --verify --deep --strict "
                f"({target}): {cs.stderr or cs.stdout}"
            )

    # Tool capability preflight (read-only) before any backup or mutation.
    plist_probe = os.path.join(staged_bundle, "Contents", "Info.plist")
    if os.path.isfile(plist_probe):
        pl = runner.run(
            [common.tool_bin("PLUTIL", "/usr/bin/plutil"), "-lint", plist_probe],
            timeout=10,
        )
        if pl.rc != 0:
            raise common.OpsError(
                f"plutil capability preflight failed for {plist_probe}: "
                f"{pl.stderr or pl.stdout}"
            )

    phxgpu_dst = runner.path(common.PHXGPU_ROOT)
    bundle_dst = runner.path(common.LIVE_BUNDLE_REAL)
    nvmtl_dst = runner.path(common.LIVE_NVMTL_REAL)
    gpubundles_dir = runner.path(common.GPUBUNDLES_DIR)
    bundle_link = runner.path(common.LIVE_BUNDLE_SYMLINK)
    nvmtl_link = runner.path(common.LIVE_NVMTL_SYMLINK)
    kext_dst = runner.path(common.PHXACCEL_KEXT)

    nvmtl_ops = _plan_nvmtl_ops(staged_nvmtl, nvmtl_dst)

    symlink_ops: list[dict[str, Any]] = []
    for link_p, target_p in (
        (bundle_link, bundle_dst),
        (nvmtl_link, nvmtl_dst),
    ):
        if os.path.lexists(link_p):
            if os.path.islink(link_p):
                if os.readlink(link_p) == target_p:
                    symlink_ops.append({
                        "path": link_p, "target": target_p, "action": "preserve",
                    })
                else:
                    symlink_ops.append({
                        "path": link_p, "target": target_p, "action": "replace",
                    })
            else:
                symlink_ops.append({
                    "path": link_p, "target": target_p, "action": "preserve",
                    "reason": "existing non-symlink path left untouched",
                })
        else:
            symlink_ops.append({
                "path": link_p, "target": target_p, "action": "create",
            })

    trust_stage = os.path.dirname(os.path.abspath(staged_bundle))
    trust_plan = mutate_ops.plan_trust_sync(
        runner,
        stage_dir=trust_stage,
        rebuild_auxkc=rebuild_auxkc,
        staged_phxaccel_kext=staged_phxaccel,
        trust_list_plan_verified=True,
        verify_signatures=True,
    )
    auxkc_plan = trust_plan.get("auxkc_plan")

    existing_cfgs = [
        runner.path(c) for c in common.STARTUP_CONFIGS if os.path.isfile(runner.path(c))
    ]
    effective_boot_args: str | None = reseal_boot_args
    reseal_plan: dict[str, Any] | None = None
    if existing_cfgs:
        if effective_boot_args is None:
            raw_args, _source = inspect_ops.read_boot_args(runner)
            effective_boot_args = raw_args
        reseal_plan = mutate_ops.run_reseal(
            runner,
            boot_args=effective_boot_args,
            configs=existing_cfgs,
            dry_run=True,
        )
        if not reseal_plan.get("boot_args"):
            raise common.OpsError(
                "startup configs exist but boot-args are unavailable for reseal; "
                "pass --boot-args or run with a readable boot-args source"
            )

    capability_preflight = None
    if rebuild_auxkc:
        capability_preflight = mutate_ops.preflight_kmutil_capability(runner)

    # Transaction targets -- every path that may be replaced or created,
    # including configs, caches, trust list, AuxKC and optional artifacts.
    targets: list[dict[str, Any]] = []

    def add(
        live: str, system: str, restore: str, label: str,
        preserve: bool = False, hardlink_backup: bool = False,
    ) -> None:
        targets.append({
            "live_path": live,
            "system_path": system,
            "restore": restore,
            "label": label,
            "preserve": preserve,
            "hardlink_backup": hardlink_backup,
        })

    add(bundle_dst, common.LIVE_BUNDLE_REAL, "atomic", "NVMTLDriver.bundle")
    if not os.path.lexists(nvmtl_dst):
        add(nvmtl_dst, common.LIVE_NVMTL_REAL, "atomic", "nvmtl directory")
    # Always cover the live configs and caches in the manifest (preserve-on-rollback
    # if untouched, restore-if-changed).
    for name in ("nvrm610.conf", "app-profiles.conf"):
        live_cfg = os.path.join(nvmtl_dst, name)
        add(
            live_cfg,
            common.LIVE_NVMTL_REAL + "/" + name,
            "inplace" if name == "nvrm610.conf" else "atomic",
            name,
            preserve=not any(
                op["dst"] == live_cfg and op["kind"] != "preserve" for op in nvmtl_ops
            ),
        )
    for cache_name in ("aircache", "spvcache"):
        live_cache = os.path.join(nvmtl_dst, cache_name)
        if os.path.lexists(live_cache):
            add(
                live_cache,
                common.LIVE_NVMTL_REAL + "/" + cache_name,
                "atomic",
                cache_name,
                preserve=True,
            )
    for op in nvmtl_ops:
        if op["kind"] == "preserve":
            continue
        live = op["dst"]
        if any(t["live_path"] == live for t in targets):
            continue
        restore = "inplace" if op["kind"] == "nvrm_inplace_create" else "atomic"
        add(
            live,
            common.LIVE_NVMTL_REAL + "/" + op["name"],
            restore,
            op["name"],
        )
    for op in symlink_ops:
        add(
            op["path"],
            common.LIVE_BUNDLE_SYMLINK if op["path"] == bundle_link else common.LIVE_NVMTL_SYMLINK,
            "atomic",
            os.path.basename(op["path"]) + " symlink",
            preserve=op["action"] == "preserve",
        )
    if staged_phxaccel:
        add(kext_dst, common.PHXACCEL_KEXT, "atomic", "PhxAccel.kext")
    add(
        runner.path(common.NMTRUST_LIST_KEXT),
        common.NMTRUST_LIST_KEXT,
        "atomic",
        "NMTrustList.kext",
    )
    if rebuild_auxkc:
        add(
            runner.path(common.AUXKC_PATH),
            common.AUXKC_PATH,
            "atomic",
            "AuxiliaryKernelExtensions.kc",
        )
    for cfg_path in existing_cfgs:
        cfg_sys = next(
            (c for c in common.STARTUP_CONFIGS if runner.path(c) == cfg_path),
            cfg_path,
        )
        add(cfg_path, cfg_sys, "atomic", os.path.basename(cfg_path), hardlink_backup=True)
        add(cfg_path + ".bak-reseal", cfg_sys + ".bak-reseal", "atomic", os.path.basename(cfg_path) + ".bak-reseal")

    return {
        "release_dir": rel_abs,
        "manifest_check": manifest_check,
        "staged_bundle": staged_bundle,
        "staged_nvmtl": staged_nvmtl,
        "staged_phxaccel": staged_phxaccel,
        "codesign_targets": codesign_targets,
        "codesign_verified_count": len(codesign_targets),
        "trust_stage": trust_stage,
        "trust_plan": trust_plan,
        "auxkc_plan": auxkc_plan,
        "nvmtl_ops": nvmtl_ops,
        "symlink_ops": symlink_ops,
        "bundle_dst": bundle_dst,
        "nvmtl_dst": nvmtl_dst,
        "bundle_link": bundle_link,
        "nvmtl_link": nvmtl_link,
        "phxaccel_dst": kext_dst,
        "existing_cfgs": existing_cfgs,
        "effective_boot_args": effective_boot_args,
        "reseal_plan": reseal_plan,
        "rebuild_auxkc": rebuild_auxkc,
        "capability_preflight": capability_preflight,
        "targets": targets,
    }


def _repatch_trust_result(
    plan: dict[str, Any],
    *,
    staged: dict[str, Any] | None = None,
    candidate: dict[str, Any] | None = None,
    applied: bool = False,
) -> dict[str, Any]:
    trust_plan = plan["trust_plan"]
    auxkc_plan = plan.get("auxkc_plan")
    if applied and candidate and candidate.get("create_argv"):
        auxkc_cmd = candidate["create_argv"]
    else:
        auxkc_cmd = trust_plan.get("auxkc_command") or []
    res = {
        "command": "trust-sync",
        "dry_run": not applied,
        "applied": applied,
        "gpu_root": trust_plan["gpu_root"],
        "target_kext": trust_plan["target_kext"],
        "unique_cdhash_count": trust_plan["unique_cdhash_count"],
        "cdhashes": trust_plan["cdhashes"],
        "added": trust_plan["added"],
        "stale_removed": trust_plan["stale_removed"],
        "verified_images": trust_plan["verified_images"],
        "auxkc_rebuild_planned": trust_plan["auxkc_rebuild_planned"],
        "auxkc_command": auxkc_cmd,
        "auxkc_candidate": candidate,
        "trust_list_staged_verified": bool(staged and staged.get("codesign_verified")),
    }
    if staged:
        res["staged_trust_kext"] = staged["kext_path"]
    return res


def execute_repatch_plan(
    runner: common.CommandRunner,
    plan: dict[str, Any],
    txn: Any | None,
    *,
    dry_run: bool = True,
) -> dict[str, Any]:
    """Execute (or plan) the system installation against a prepared transaction."""
    from . import transaction as tx

    steps: list[dict[str, Any]] = []
    if dry_run:
        if plan["staged_phxaccel"]:
            steps.append({"step": "install_phxaccel", "status": "planned", "source": plan["staged_phxaccel"]})
        steps.append({"step": "install_trust_list", "status": "planned", "target": common.NMTRUST_LIST_KEXT})
        steps.append({
            "step": "install_bundle",
            "status": "planned",
            "source": plan["staged_bundle"],
            "target": plan["bundle_dst"],
        })
        steps.append({
            "step": "install_nvmtl",
            "status": "planned",
            "source": plan["staged_nvmtl"],
            "target": plan["nvmtl_dst"],
        })
        steps.append({"step": "ensure_symlinks", "status": "planned"})
        if plan["rebuild_auxkc"] and plan.get("auxkc_plan"):
            steps.append({"step": "build_auxkc_candidate", "status": "planned"})
            steps.append({"step": "inspect_auxkc_candidate", "status": "planned"})
            steps.append({"step": "publish_auxkc", "status": "planned"})
        steps.append({"step": "trust_sync", "status": "planned", "cdhashes": plan["trust_plan"]["unique_cdhash_count"]})
        if plan.get("reseal_plan"):
            steps.append({"step": "reseal", "status": "planned", "configs": len(plan["existing_cfgs"])})
        return {
            "command": "repatch",
            "dry_run": True,
            "applied": False,
            "release_dir": plan["release_dir"],
            "manifest_check": plan["manifest_check"],
            "codesign_verified_count": plan["codesign_verified_count"],
            "steps": steps,
            "trust_sync": _repatch_trust_result(plan, applied=False),
            "reseal": plan.get("reseal_plan"),
            "post_ota_check": None,
            "backup_targets": [
                {"system_path": t["system_path"], "restore": t["restore"], "preserve": t["preserve"]}
                for t in plan["targets"]
            ],
        }

    if txn is None:
        raise common.OpsError("internal error: apply requires a prepared transaction")

    # 1. Materialise and verify the generated trust list in staging before
    #    finalising the required-bundle validation (first install has no live
    #    NMTrustList.kext yet).
    staged = mutate_ops.stage_trust_kext(
        runner,
        plist_xml=plan["trust_plan"]["trust_list_plist_xml"],
        staging_dir=os.path.join(txn.staging_dir, "trust"),
        expected_hashes=plan["trust_plan"]["cdhashes"],
    )
    steps.append({"step": "stage_trust_list", "status": "done", "staged_path": staged["kext_path"]})
    txn.mark_step("stage_trust_list", status="done")

    auxkc_plan = None
    if plan["rebuild_auxkc"]:
        cand_path = os.path.join(txn.staging_dir, "AuxiliaryKernelExtensions.kc")
        auxkc_plan = mutate_ops.plan_auxkc_build(
            runner,
            staged_phxaccel_kext=plan["staged_phxaccel"],
            staged_trust_kext=staged["kext_path"],
            trust_list_plan_verified=True,
            verify_signatures=True,
            candidate_path=cand_path,
        )
        # Candidate must use a staging path, never the live AuxKC destination.
        if not auxkc_plan.get("candidate_is_staging"):
            raise common.OpsError("candidate AuxKC path must differ from live AuxKC path")

    # 2. Install PhxAccel kext (if staged) so the final bundle path exists for
    #    the AuxKC build.
    if plan["staged_phxaccel"]:
        txn.install_tree(
            plan["phxaccel_dst"], plan["staged_phxaccel"], step="install_phxaccel"
        )
        steps.append({"step": "install_phxaccel", "status": "done", "target": plan["phxaccel_dst"]})
        txn.mark_step("install_phxaccel", status="done")

    # 3. Install the verified NMTrustList.kext atomically at its final path.
    txn.install_tree(
        runner.path(common.NMTRUST_LIST_KEXT), staged["kext_path"], step="install_trust_list"
    )
    mutate_ops.verify_installed_trust_kext(
        runner,
        kext_path=runner.path(common.NMTRUST_LIST_KEXT),
        expected_hashes=plan["trust_plan"]["cdhashes"],
    )
    steps.append({"step": "install_trust_list", "status": "done", "target": common.NMTRUST_LIST_KEXT})
    txn.mark_step("install_trust_list", status="done")

    # 4. Build and inspect the candidate AuxKC in staging with final bundle paths
    #    BEFORE touching the running driver or publishing the kernel cache.
    candidate: dict[str, Any] | None = None
    if auxkc_plan is not None:
        candidate = mutate_ops.build_auxkc_candidate(
            runner,
            auxkc_plan=auxkc_plan,
            candidate_path=auxkc_plan["candidate_path"],
        )
        steps.append({
            "step": "build_auxkc_candidate",
            "status": "done",
            "candidate_path": candidate["candidate_path"],
            "sha256": candidate["sha256"],
        })
        steps.append({
            "step": "inspect_auxkc_candidate",
            "status": "done",
            "bundle_ids": candidate["validation"]["required_present"],
            "preserved": candidate["validation"]["preserved_present"],
        })
        txn.mark_step("build_auxkc_candidate", status="done")

    # 5. Install driver bundle and nvmtl tree via atomic swaps (never sign or
    #    overwrite the live driver in place).
    txn.install_tree(
        plan["bundle_dst"], plan["staged_bundle"], step="install_bundle"
    )
    steps.append({"step": "install_bundle", "status": "done", "target": plan["bundle_dst"]})
    txn.mark_step("install_bundle", status="done")

    if not os.path.isdir(plan["nvmtl_dst"]) or os.path.islink(plan["nvmtl_dst"]):
        txn.ensure_dir(plan["nvmtl_dst"])
    for op in plan["nvmtl_ops"]:
        if op["kind"] == "preserve":
            continue
        if op["kind"] == "nvrm_inplace_create":
            with open(op["src"], "rb") as fh:
                data = fh.read()
            txn.write_inplace(op["dst"], data, step="install_nvmtl")
        elif op["kind"] == "symlink":
            txn.ensure_symlink(op["dst"], op["target"], step="install_nvmtl")
        elif op["kind"] == "file":
            txn.install_file(op["dst"], src_file=op["src"], step="install_nvmtl")
    steps.append({"step": "install_nvmtl", "status": "done", "target": plan["nvmtl_dst"]})
    txn.mark_step("install_nvmtl", status="done")

    for op in plan["symlink_ops"]:
        if op["action"] == "preserve":
            continue
        txn.ensure_symlink(op["path"], op["target"], step="ensure_symlinks")
    steps.append({"step": "ensure_symlinks", "status": "done"})
    txn.mark_step("ensure_symlinks", status="done")

    # 6. Publish the already-inspected candidate AuxKC atomically.
    if candidate is not None:
        txn.install_file(
            runner.path(common.AUXKC_PATH),
            src_file=candidate["candidate_path"],
            step="publish_auxkc",
        )
        published = runner.path(common.AUXKC_PATH)
        if common.sha256_file(published) != candidate["sha256"]:
            raise common.OpsError("published AuxKC does not match verified candidate")
        steps.append({"step": "publish_auxkc", "status": "done", "target": common.AUXKC_PATH})
        txn.mark_step("publish_auxkc", status="done")

    mutate_ops.verify_installed_trust_kext(
        runner,
        kext_path=runner.path(common.NMTRUST_LIST_KEXT),
        expected_hashes=plan["trust_plan"]["cdhashes"],
    )
    steps.append({
        "step": "trust_sync",
        "status": "done",
        "cdhashes": plan["trust_plan"]["unique_cdhash_count"],
    })
    txn.mark_step("trust_sync", status="done")

    # 7. Reseal startup configs (transaction snapshotted them before any change).
    reseal_res: dict[str, Any] | None = None
    if plan.get("reseal_plan") and plan["existing_cfgs"]:
        needs_reseal = any(
            bool(c.get("needs_write"))
            for c in (plan["reseal_plan"].get("configs") or [])
        )
        if needs_reseal:
            dirty_targets = []
            for cfg_path in plan["existing_cfgs"]:
                dirty_targets.append(cfg_path)
                dirty_targets.append(cfg_path + ".bak-reseal")
            txn.mark_dirty(dirty_targets)
        reseal_res = mutate_ops.run_reseal(
            runner,
            boot_args=plan["effective_boot_args"],
            configs=plan["existing_cfgs"],
            dry_run=False,
        )
        steps.append({
            "step": "reseal",
            "status": "done" if needs_reseal else "unchanged",
            "configs": len(plan["existing_cfgs"]),
        })
        txn.mark_step("reseal", status="done")
    else:
        steps.append({"step": "reseal", "status": "skipped"})

    verify_res = inspect_ops.run_ota_check(runner)

    return {
        "command": "repatch",
        "dry_run": False,
        "applied": True,
        "release_dir": plan["release_dir"],
        "manifest_check": plan["manifest_check"],
        "codesign_verified_count": plan["codesign_verified_count"],
        "steps": steps,
        "trust_sync": _repatch_trust_result(
            plan, staged=staged, candidate=candidate, applied=True
        ),
        "reseal": reseal_res,
        "post_ota_check": verify_res,
    }


def _run_owned_transaction(
    runner: common.CommandRunner,
    *,
    plan: dict[str, Any],
    backup_dir: str | None,
    purpose: str,
    dry_run: bool,
) -> dict[str, Any]:
    """Execute a plan in an owned transaction with automatic rollback."""
    from . import transaction as tx

    if dry_run:
        return execute_repatch_plan(runner, plan, None, dry_run=True)

    txn = tx.SetupTransaction(runner, backup_dir=backup_dir, purpose=purpose)
    txn.acquire()
    try:
        txn.prepare(plan["targets"])
        txn.begin()
    except BaseException as exc:
        txn.abort_before_change()
        raise common.OpsError(f"failed to prepare durable backup transaction: {exc}") from exc

    try:
        res = execute_repatch_plan(runner, plan, txn, dry_run=False)
        txn.commit()
    except tx.RollbackError:
        raise
    except BaseException as exc:
        if not any(e.get("dirty") for e in txn.entries):
            txn.abort_before_change()
            raise common.OpsError(str(exc)) from exc
        try:
            rb = txn.rollback(reason=f"{purpose} failed: {exc}")
        except tx.RollbackError as rb_exc:
            raise common.OpsError(
                f"{exc}; automatic rollback FAILED: {rb_exc}; "
                f"evidence preserved at {txn.backup_dir}; "
                f"recovery: {tx.recovery_command(runner, txn.backup_dir)}"
            ) from exc
        raise common.OpsError(
            f"{exc}; automatic rollback restored {len(rb.get('entries', []))} artifact(s) "
            f"from {txn.backup_dir}; "
            f"recovery: {tx.recovery_command(runner, txn.backup_dir)}"
        ) from exc

    res.update({
        "backup_dir": txn.backup_dir,
        "manifest_path": txn.manifest_path,
        "rollback_command": tx.recovery_command(runner, txn.backup_dir),
        "rollback_command_verified": True,
    })
    return res


def run_repatch(
    runner: common.CommandRunner,
    *,
    release_dir: str,
    reseal_boot_args: str | None = None,
    rebuild_auxkc: bool = True,
    dry_run: bool = True,
    backup_dir: str | None = None,
    transaction: Any | None = None,
    plan: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """Post-OTA one-shot workflow: validate release dir -> install/restore PhxGPU tree &
    symlinks -> re-sign/verify -> trust-sync (exact CDHashes + AuxKC 5-kext guard) ->
    reseal startup configs -> verify.  Uses the shared durable setup transaction."""
    from . import transaction as tx

    if transaction is None:
        recovered = tx.recover_interrupted_setup(runner, dry_run=dry_run)
    else:
        recovered = None

    if plan is None:
        plan = plan_repatch(
            runner,
            release_dir=release_dir,
            reseal_boot_args=reseal_boot_args,
            rebuild_auxkc=rebuild_auxkc,
        )
    if dry_run:
        res = execute_repatch_plan(runner, plan, None, dry_run=True)
        if recovered is not None:
            res["recovered_interrupted"] = recovered
        return res

    if transaction is not None:
        res = execute_repatch_plan(runner, plan, transaction, dry_run=False)
    else:
        res = _run_owned_transaction(
            runner,
            plan=plan,
            backup_dir=backup_dir,
            purpose="repatch",
            dry_run=False,
        )
    if recovered is not None:
        res["recovered_interrupted"] = recovered
    return res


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
        "backup_dir": repatch_res.get("backup_dir"),
        "manifest_path": repatch_res.get("manifest_path"),
        "rollback_command": repatch_res.get("rollback_command"),
        "recovered_interrupted": repatch_res.get("recovered_interrupted"),
    }
