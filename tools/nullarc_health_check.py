#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Strictly read-only live-host health diagnostic & gate for NullArc macOS hosts.

Inspects (or evaluates offline from --mock-json <fixture>) the core NullArc
runtime invariants without EVER mutating the system or submitting GPU work:
  1. All 7 fault sysctl counters == 0
  2. PhxBringup kKextBuild == 36 invariant (plus boot-state / startup / VCN FW)
  3. Display & presentation state (zero-copy, async flip, hwcursor, gamma backlight)
  4. NMTrust strict AMFI posture (routed == 2, hashes > 0, elsewhere == 0)
  5. Read-only nvrm610.conf & app-profiles.conf presence, permissions & syntax
     (including mandatory RDNA 3 Wave32 compute interlock checks)
  6. Optional read-only NVMTLDriver.bundle codesign / otool verification summary

Zero writes. Zero sysctl -w. Zero codesign --force. Zero GPU/Metal/Vulkan calls.
"""

from __future__ import annotations

import argparse
import datetime as _dt
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
from typing import Any, Dict, List, Optional, Tuple


SCHEMA_VERSION = "nullarc-health-check/1"

# Mandatory 7 fault sysctl counters (all must be 0 on a healthy host).
FAULT_COUNTERS: Tuple[str, ...] = (
    "debug.phx_pm_errors",
    "debug.phx_hang_kills",
    "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults",
    "debug.phxfb_zc_faults",
    "debug.phx_vcn_errors",
    "debug.phx_vcn_resets",
)

# Auxiliary fault/error counters checked if present.
AUX_FAULT_COUNTERS: Tuple[str, ...] = (
    "debug.phxfb_hwcur_errors",
    "debug.phx_gfxoff_errors",
    "debug.phx_ctx_fail_closed",
)

# Display / presentation sysctls.
DISPLAY_SYSCTLS: Tuple[str, ...] = (
    "debug.phxfb_zerocopy",
    "debug.phxfb_zc_async",
    "debug.phxfb_hwcursor",
    "debug.phxfb_hwcur_errors",
    "debug.phxfb_bl_gamma",
    "debug.phx_surfshare",
    "debug.nvaccel_iop_flip",
)

# NMTrust strict AMFI sysctls.
NMTRUST_SYSCTLS: Tuple[str, ...] = (
    "debug.nmtrust_routed",
    "debug.nmtrust_hashes",
    "debug.nmtrust_elsewhere",
    "debug.nmtrust_allowed",
    "debug.nmtrust_passed",
)

# Expected kKextBuild invariant (src/phxbringup/v2/PhxV2Tables.h).
EXPECTED_KEXT_BUILD = 36

# Canonical read-only paths on a NullArc macOS host.
DEFAULT_NVRM_CONF_PATH = "/Library/GPUBundles/nvmtl/nvrm610.conf"
DEFAULT_APP_PROFILES_PATH = "/Library/GPUBundles/nvmtl/app-profiles.conf"
DEFAULT_BUNDLE_PATH = (
    "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle"
)

# app-profiles.conf constants matching src/nmplugin/nvmtl_app_profile.h.
APP_PROFILE_NAME_MAX = 48
APP_PROFILE_MAX_LINE = 256
APP_PROFILE_MAX_PROFILES = 16
APP_PROFILE_MAX_RULES = 32
APP_PROFILE_MAX_TOKENS = 8
APP_PROFILE_WAIT_MS_MIN = 1
APP_PROFILE_WAIT_MS_MAX = 2000

_BOOL_TRUE = {"1", "on", "true", "yes"}
_BOOL_FALSE = {"0", "off", "false", "no"}
_TRISTATE_INHERIT = {"inherit", "unset", "default", "-1"}
_UNSAFE_ALLOW_NN = {"1", "all", "*"}
_NVRM_ALLOWED_PREFIXES = ("NVMTL_", "NVK_", "NVRM_", "RADV_")

STATUS_PASS = "PASS"
STATUS_WARN = "WARN"
STATUS_FAIL = "FAIL"


def _scrub_pii(text: str) -> str:
    """Scrub local usernames or private home paths from any output string."""
    text = re.sub(r"/Users/(?!Shared(?:/|$|\s))[^/\s'\"`]+", "/Users/<user>", text)
    return text


def _run_ro(cmd: List[str], timeout: float = 5.0) -> Tuple[int, str, str]:
    """Run a strictly read-only system probe command with bounded timeout."""
    try:
        proc = subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
        return proc.returncode, proc.stdout, proc.stderr
    except (FileNotFoundError, OSError, subprocess.TimeoutExpired) as exc:
        return -1, "", str(exc)


def _read_sysctl_int(name: str) -> Optional[int]:
    rc, out, _ = _run_ro(["/usr/sbin/sysctl", "-n", name], timeout=3.0)
    if rc != 0:
        return None
    raw = out.strip()
    try:
        return int(raw, 0)
    except ValueError:
        return None


def _parse_ioreg_phxbringup(text: str) -> Dict[str, Any]:
    """Extract key PhxBringup registry properties from `ioreg -r -c PhxBringup -d 1`."""
    props: Dict[str, Any] = {}
    for key in ("phx-build", "phx-boot-state", "phx-startup"):
        m = re.search(rf'"{re.escape(key)}"\s*=\s*(-?\d+)', text)
        if m:
            props[key] = int(m.group(1))
    m_vcn = re.search(r'"phx-vcn-fw-loaded"\s*=\s*(Yes|No|true|false|\d+)', text, re.I)
    if m_vcn:
        val = m_vcn.group(1).lower()
        props["phx-vcn-fw-loaded"] = val in ("yes", "true", "1")
    return props


def _read_file_snapshot(path_str: str) -> Dict[str, Any]:
    """Read-only file inspection (exists, mode, group/world writable, text)."""
    p = Path(path_str)
    info: Dict[str, Any] = {
        "path": _scrub_pii(path_str),
        "exists": False,
        "readable": False,
        "mode_octal": None,
        "group_or_world_writable": False,
        "content": None,
        "error": None,
    }
    try:
        st = p.stat()
    except FileNotFoundError:
        return info
    except OSError as exc:
        info["error"] = _scrub_pii(str(exc))
        return info

    info["exists"] = True
    mode = stat.S_IMODE(st.st_mode)
    info["mode_octal"] = f"{mode:04o}"
    info["group_or_world_writable"] = bool(mode & (stat.S_IWGRP | stat.S_IWOTH))
    try:
        info["content"] = p.read_text(encoding="utf-8", errors="replace")
        info["readable"] = True
    except OSError as exc:
        info["error"] = _scrub_pii(str(exc))
    return info


def _collect_bundle_snapshot(bundle_path: str) -> Dict[str, Any]:
    """Strictly read-only bundle presence + codesign verify + otool -L check."""
    p = Path(bundle_path)
    binary = p / "Contents" / "MacOS" / "NVMTLDriver"
    snap: Dict[str, Any] = {
        "path": _scrub_pii(bundle_path),
        "exists": p.exists(),
        "binary_exists": binary.exists(),
        "codesign_ok": None,
        "codesign_detail": None,
        "otool_ok": None,
        "linked_lib_count": None,
    }
    if not snap["exists"]:
        return snap

    rc_cs, out_cs, err_cs = _run_ro(
        ["/usr/bin/codesign", "--verify", "--deep", "--strict", str(p)],
        timeout=8.0,
    )
    snap["codesign_ok"] = rc_cs == 0
    detail = (err_cs or out_cs).strip()
    snap["codesign_detail"] = _scrub_pii(detail) if detail else ("valid" if rc_cs == 0 else "verify-failed")

    if snap["binary_exists"]:
        rc_ot, out_ot, _ = _run_ro(["/usr/bin/otool", "-L", str(binary)], timeout=5.0)
        snap["otool_ok"] = rc_ot == 0
        if rc_ot == 0:
            libs = [ln.strip() for ln in out_ot.splitlines()[1:] if ln.strip()]
            snap["linked_lib_count"] = len(libs)
    return snap


def collect_live_snapshot(
    nvrm_conf_path: str = DEFAULT_NVRM_CONF_PATH,
    app_profiles_path: str = DEFAULT_APP_PROFILES_PATH,
    bundle_path: str = DEFAULT_BUNDLE_PATH,
    skip_bundle: bool = False,
) -> Dict[str, Any]:
    """Collect a strictly read-only snapshot from the live macOS host."""
    sysctls: Dict[str, Optional[int]] = {}
    all_keys = list(
        dict.fromkeys(FAULT_COUNTERS + AUX_FAULT_COUNTERS + DISPLAY_SYSCTLS + NMTRUST_SYSCTLS)
    )
    for key in all_keys:
        sysctls[key] = _read_sysctl_int(key)

    rc_io, out_io, _ = _run_ro(["/usr/sbin/ioreg", "-r", "-c", "PhxBringup", "-d", "1"], timeout=5.0)
    ioreg_props = _parse_ioreg_phxbringup(out_io) if rc_io == 0 else {}

    snapshot: Dict[str, Any] = {
        "source": "live",
        "sysctls": sysctls,
        "ioreg": ioreg_props,
        "nvrm610_conf": _read_file_snapshot(nvrm_conf_path),
        "app_profiles_conf": _read_file_snapshot(app_profiles_path),
    }
    if not skip_bundle:
        snapshot["bundle"] = _collect_bundle_snapshot(bundle_path)
    return snapshot


# ---------------------------------------------------------------------------
# Pure offline parsers & validators
# ---------------------------------------------------------------------------

def validate_nvrm610_conf(text: str) -> Dict[str, Any]:
    """Validate nvrm610.conf syntax and RDNA 3 Wave32 compute interlock invariants."""
    errors: List[str] = []
    warnings: List[str] = []
    knobs: Dict[str, str] = {}
    unknown_prefix_keys: List[str] = []

    for lineno, raw_line in enumerate(text.splitlines(), start=1):
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        if "=" not in line:
            errors.append(f"line {lineno}: missing '=' delimiter")
            continue
        key, val = line.split("=", 1)
        key = key.strip()
        val = val.strip()
        if not key or not re.match(r"^[A-Za-z_][A-Za-z0-9_]*$", key):
            errors.append(f"line {lineno}: invalid key syntax {key!r}")
            continue
        if any(ch in val for ch in ("\0", "\r")):
            errors.append(f"line {lineno}: control character in value for {key}")
            continue
        if not key.startswith(_NVRM_ALLOWED_PREFIXES):
            unknown_prefix_keys.append(key)
        knobs[key] = val

    if unknown_prefix_keys:
        warnings.append(
            "non-driver keys ignored by NVMTL constructor: " + ", ".join(sorted(set(unknown_prefix_keys)))
        )

    # Wave32 compute interlock invariant checks:
    wave = knobs.get("NVMTL_COMPUTE_WAVE_SIZE")
    if wave is None:
        warnings.append("NVMTL_COMPUTE_WAVE_SIZE not explicitly set (expected 32 for RDNA 3 interlock)")
    elif wave != "32":
        errors.append(f"NVMTL_COMPUTE_WAVE_SIZE={wave!r} violates RDNA 3 Wave32 interlock (expected '32')")

    radv_perftest = knobs.get("RADV_PERFTEST")
    if radv_perftest is not None:
        tokens = [t.strip() for t in radv_perftest.split(",") if t.strip()]
        if "cswave32" not in tokens:
            errors.append("RADV_PERFTEST is set without 'cswave32' (required by Wave32 interlock)")

    allow_nn = knobs.get("NVMTL_ALLOW_NN")
    if allow_nn is not None:
        parts = [p.strip() for p in allow_nn.split(",") if p.strip()]
        if not parts:
            warnings.append("NVMTL_ALLOW_NN is empty")
        else:
            bad = [p for p in parts if p.lower() in _UNSAFE_ALLOW_NN]
            if bad:
                errors.append(
                    f"NVMTL_ALLOW_NN contains unbounded wildcard/global value ({', '.join(bad)}); "
                    "must name exact bounded processes only"
                )

    return {
        "valid": len(errors) == 0,
        "knob_count": len(knobs),
        "knobs": knobs,
        "errors": errors,
        "warnings": warnings,
    }


def _tokenize_app_profile_line(line: str) -> Optional[List[str]]:
    """Mirror nvmtl_profile_tokenize() from src/nmplugin/nvmtl_app_profile.h."""
    tokens: List[str] = []
    i = 0
    n = len(line)
    while True:
        while i < n and line[i] in (" ", "\t", "\r"):
            i += 1
        if i >= n:
            return tokens
        if len(tokens) == APP_PROFILE_MAX_TOKENS:
            return None
        if line[i] == '"':
            i += 1
            start = i
            while i < n and line[i] != '"':
                i += 1
            if i >= n or line[i] != '"':
                return None  # unterminated quote
            tokens.append(line[start:i])
            i += 1
            if i < n and line[i] not in (" ", "\t", "\r"):
                return None
        else:
            start = i
            while i < n and line[i] not in (" ", "\t", "\r"):
                i += 1
            tokens.append(line[start:i])


def validate_app_profiles_conf(text: str) -> Dict[str, Any]:
    """Validate app-profiles.conf grammar matching src/nmplugin/nvmtl_app_profile.h."""
    errors: List[str] = []
    warnings: List[str] = []
    profiles: Dict[str, Dict[str, Any]] = {}
    rules: List[Dict[str, Any]] = []

    for lineno, raw_line in enumerate(text.splitlines(), start=1):
        stripped = raw_line.lstrip(" \t\r")
        if not stripped or stripped.startswith("#"):
            continue
        if len(raw_line.encode("utf-8")) >= APP_PROFILE_MAX_LINE:
            errors.append(f"line {lineno}: directive exceeds {APP_PROFILE_MAX_LINE - 1} byte limit")
            continue

        tok = _tokenize_app_profile_line(raw_line)
        if tok is None:
            errors.append(f"line {lineno}: invalid tokenization (unterminated quote or >{APP_PROFILE_MAX_TOKENS} tokens)")
            continue
        if not tok:
            continue

        cmd = tok[0]
        if cmd == "profile":
            if len(tok) < 2 or not tok[1] or len(tok[1]) >= APP_PROFILE_NAME_MAX:
                errors.append(f"line {lineno}: invalid profile name")
                continue
            if len(profiles) >= APP_PROFILE_MAX_PROFILES:
                errors.append(f"line {lineno}: exceeds maximum {APP_PROFILE_MAX_PROFILES} profiles")
                continue
            pname = tok[1]
            if pname in profiles:
                errors.append(f"line {lineno}: duplicate profile {pname!r}")
                continue
            opts: Dict[str, str] = {}
            line_ok = True
            for opt in tok[2:]:
                if "=" not in opt:
                    errors.append(f"line {lineno}: bare option {opt!r} missing '='")
                    line_ok = False
                    continue
                k, v = opt.split("=", 1)
                if k == "unroll":
                    if v not in _BOOL_TRUE and v not in _BOOL_FALSE:
                        errors.append(f"line {lineno}: invalid boolean for unroll={v!r}")
                        line_ok = False
                elif k in ("surface_commit_wait", "schedule_after_surface_writes", "ws_wait_internal"):
                    if v not in _BOOL_TRUE and v not in _BOOL_FALSE and v not in _TRISTATE_INHERIT:
                        errors.append(f"line {lineno}: invalid tristate for {k}={v!r}")
                        line_ok = False
                elif k == "surface_commit_wait_ms":
                    if v not in _TRISTATE_INHERIT:
                        if not v or not v.isdigit():
                            errors.append(f"line {lineno}: invalid numeric value for surface_commit_wait_ms={v!r}")
                            line_ok = False
                        else:
                            ms = int(v)
                            if ms < APP_PROFILE_WAIT_MS_MIN or ms > APP_PROFILE_WAIT_MS_MAX:
                                warnings.append(
                                    f"line {lineno}: surface_commit_wait_ms={ms} will be clamped to "
                                    f"{APP_PROFILE_WAIT_MS_MIN}..{APP_PROFILE_WAIT_MS_MAX} by driver"
                                )
                else:
                    errors.append(f"line {lineno}: unknown profile option {k!r}")
                    line_ok = False
                opts[k] = v
            if line_ok:
                profiles[pname] = opts
        elif cmd == "app":
            if (
                len(tok) != 3
                or not tok[1]
                or not tok[2]
                or len(tok[1]) >= APP_PROFILE_NAME_MAX
                or len(tok[2]) >= APP_PROFILE_NAME_MAX
            ):
                errors.append(f"line {lineno}: invalid 'app' rule syntax")
                continue
            if len(rules) >= APP_PROFILE_MAX_RULES:
                errors.append(f"line {lineno}: exceeds maximum {APP_PROFILE_MAX_RULES} rules")
                continue
            rules.append({"kind": "app", "app": tok[1], "profile": tok[2], "line": lineno})
        elif cmd == "deny":
            if len(tok) != 2 or not tok[1] or len(tok[1]) >= APP_PROFILE_NAME_MAX:
                errors.append(f"line {lineno}: invalid 'deny' rule syntax")
                continue
            if len(rules) >= APP_PROFILE_MAX_RULES:
                errors.append(f"line {lineno}: exceeds maximum {APP_PROFILE_MAX_RULES} rules")
                continue
            rules.append({"kind": "deny", "app": tok[1], "line": lineno})
        else:
            errors.append(f"line {lineno}: unknown directive {cmd!r}")

    for rule in rules:
        if rule["kind"] == "app" and rule["profile"] not in profiles:
            errors.append(
                f"line {rule['line']}: app rule for {rule['app']!r} references undefined profile {rule['profile']!r}"
            )

    return {
        "valid": len(errors) == 0,
        "profile_count": len(profiles),
        "rule_count": len(rules),
        "profiles": sorted(profiles.keys()),
        "errors": errors,
        "warnings": warnings,
    }


# ---------------------------------------------------------------------------
# Health evaluation engine
# ---------------------------------------------------------------------------

def _mk_check(
    check_id: str,
    category: str,
    status: str,
    summary: str,
    details: Optional[Dict[str, Any]] = None,
) -> Dict[str, Any]:
    return {
        "id": check_id,
        "category": category,
        "status": status,
        "summary": summary,
        "details": details or {},
    }


def evaluate_health(snapshot: Dict[str, Any]) -> Dict[str, Any]:
    """Evaluate a live or mocked host snapshot and return a structured health report."""
    checks: List[Dict[str, Any]] = []
    sysctls: Dict[str, Any] = snapshot.get("sysctls") or {}
    ioreg: Dict[str, Any] = snapshot.get("ioreg") or {}

    # 1. All 7 mandatory fault counters
    fault_values: Dict[str, Optional[int]] = {}
    nonzero_faults: Dict[str, int] = {}
    missing_faults: List[str] = []
    for key in FAULT_COUNTERS:
        val = sysctls.get(key)
        fault_values[key] = val
        if val is None:
            missing_faults.append(key)
        elif not isinstance(val, int) or isinstance(val, bool) or val != 0:
            nonzero_faults[key] = val

    if nonzero_faults:
        fault_status = STATUS_FAIL
        fault_summary = (
            f"Non-zero fault counter(s): "
            + ", ".join(f"{k}={v}" for k, v in nonzero_faults.items())
        )
    elif missing_faults:
        fault_status = STATUS_FAIL
        fault_summary = f"Missing {len(missing_faults)}/7 fault counter sysctl(s): {', '.join(missing_faults)}"
    else:
        fault_status = STATUS_PASS
        fault_summary = "All 7 fault counters are 0"

    checks.append(
        _mk_check(
            "fault_counters",
            "faults",
            fault_status,
            fault_summary,
            {
                "counters": fault_values,
                "nonzero": nonzero_faults,
                "missing": missing_faults,
            },
        )
    )

    # Auxiliary fault counters (checked when present)
    aux_nonzero: Dict[str, int] = {}
    aux_present: Dict[str, int] = {}
    for key in AUX_FAULT_COUNTERS:
        val = sysctls.get(key)
        if val is not None:
            aux_present[key] = val
            if not isinstance(val, int) or isinstance(val, bool) or val != 0:
                aux_nonzero[key] = val
    if aux_present:
        checks.append(
            _mk_check(
                "aux_fault_counters",
                "faults",
                STATUS_FAIL if aux_nonzero else STATUS_PASS,
                (
                    "Non-zero auxiliary error counter(s): "
                    + ", ".join(f"{k}={v}" for k, v in aux_nonzero.items())
                    if aux_nonzero
                    else f"All {len(aux_present)} present auxiliary error counter(s) are 0"
                ),
                {"counters": aux_present, "nonzero": aux_nonzero},
            )
        )

    # 2. PhxBringup kKextBuild == 36 & boot state
    phx_build = ioreg.get("phx-build")
    boot_state = ioreg.get("phx-boot-state")
    startup = ioreg.get("phx-startup")
    vcn_fw = ioreg.get("phx-vcn-fw-loaded")

    if phx_build is None:
        build_status = STATUS_FAIL
        build_summary = "PhxBringup ioreg property 'phx-build' missing (kext not loaded?)"
    elif phx_build != EXPECTED_KEXT_BUILD:
        build_status = STATUS_FAIL
        build_summary = f"phx-build={phx_build} violates kKextBuild={EXPECTED_KEXT_BUILD} invariant"
    elif boot_state is not None and boot_state != 2:
        build_status = STATUS_WARN
        build_summary = f"phx-build={phx_build} OK, but phx-boot-state={boot_state} (expected 2)"
    elif vcn_fw is False:
        build_status = STATUS_WARN
        build_summary = f"phx-build={phx_build} OK, but phx-vcn-fw-loaded=No"
    else:
        build_status = STATUS_PASS
        build_summary = (
            f"phx-build={phx_build} (kKextBuild={EXPECTED_KEXT_BUILD}), "
            f"boot-state={boot_state}, startup={startup}, vcn-fw={vcn_fw}"
        )

    checks.append(
        _mk_check(
            "phx_build_identity",
            "kernel",
            build_status,
            build_summary,
            {
                "phx-build": phx_build,
                "expected_build": EXPECTED_KEXT_BUILD,
                "phx-boot-state": boot_state,
                "phx-startup": startup,
                "phx-vcn-fw-loaded": vcn_fw,
            },
        )
    )

    # 3. Display & presentation state (zero-copy, async, hwcursor, gamma backlight)
    zc = sysctls.get("debug.phxfb_zerocopy")
    zc_async = sysctls.get("debug.phxfb_zc_async")
    hwcur = sysctls.get("debug.phxfb_hwcursor")
    hwcur_err = sysctls.get("debug.phxfb_hwcur_errors")
    bl_gamma = sysctls.get("debug.phxfb_bl_gamma")
    surfshare = sysctls.get("debug.phx_surfshare")
    iop_flip = sysctls.get("debug.nvaccel_iop_flip")

    disp_notes: List[str] = []
    disp_status = STATUS_PASS
    if zc is None:
        disp_status = STATUS_WARN
        disp_notes.append("debug.phxfb_zerocopy unavailable")
    elif zc != 1:
        disp_status = STATUS_WARN
        disp_notes.append(f"zero-copy disabled (debug.phxfb_zerocopy={zc})")
    if hwcur_err is not None and hwcur_err != 0:
        disp_status = STATUS_FAIL
        disp_notes.append(f"hwcursor errors={hwcur_err}")
    if bl_gamma is None:
        if disp_status == STATUS_PASS:
            disp_status = STATUS_WARN
        disp_notes.append("debug.phxfb_bl_gamma unavailable")

    disp_summary = (
        f"zerocopy={zc}, zc_async={zc_async}, hwcursor={hwcur} (err={hwcur_err}), "
        f"bl_gamma={bl_gamma}"
    )
    if disp_notes:
        disp_summary += " [" + "; ".join(disp_notes) + "]"

    checks.append(
        _mk_check(
            "display_state",
            "display",
            disp_status,
            disp_summary,
            {
                "debug.phxfb_zerocopy": zc,
                "debug.phxfb_zc_async": zc_async,
                "debug.phxfb_hwcursor": hwcur,
                "debug.phxfb_hwcur_errors": hwcur_err,
                "debug.phxfb_bl_gamma": bl_gamma,
                "debug.phx_surfshare": surfshare,
                "debug.nvaccel_iop_flip": iop_flip,
                "notes": disp_notes,
            },
        )
    )

    # 4. NMTrust strict AMFI posture
    nmt_routed = sysctls.get("debug.nmtrust_routed")
    nmt_hashes = sysctls.get("debug.nmtrust_hashes")
    nmt_elsewhere = sysctls.get("debug.nmtrust_elsewhere")
    nmt_allowed = sysctls.get("debug.nmtrust_allowed")
    nmt_passed = sysctls.get("debug.nmtrust_passed")

    nmt_errors: List[str] = []
    if nmt_routed is None:
        nmt_errors.append("debug.nmtrust_routed missing")
    elif nmt_routed != 2:
        nmt_errors.append(f"debug.nmtrust_routed={nmt_routed} (expected 2)")
    if nmt_hashes is None:
        nmt_errors.append("debug.nmtrust_hashes missing")
    elif nmt_hashes <= 0:
        nmt_errors.append(f"debug.nmtrust_hashes={nmt_hashes} (expected > 0)")
    if nmt_elsewhere is None:
        nmt_errors.append("debug.nmtrust_elsewhere missing")
    elif nmt_elsewhere != 0:
        nmt_errors.append(f"debug.nmtrust_elsewhere={nmt_elsewhere} (expected 0)")

    checks.append(
        _mk_check(
            "nmtrust_amfi",
            "security",
            STATUS_FAIL if nmt_errors else STATUS_PASS,
            (
                "NMTrust invariant violation: " + "; ".join(nmt_errors)
                if nmt_errors
                else (
                    f"NMTrust active: routed={nmt_routed}, hashes={nmt_hashes}, "
                    f"elsewhere={nmt_elsewhere}, allowed={nmt_allowed}"
                )
            ),
            {
                "debug.nmtrust_routed": nmt_routed,
                "debug.nmtrust_hashes": nmt_hashes,
                "debug.nmtrust_elsewhere": nmt_elsewhere,
                "debug.nmtrust_allowed": nmt_allowed,
                "debug.nmtrust_passed": nmt_passed,
                "errors": nmt_errors,
            },
        )
    )

    # 5a. nvrm610.conf presence, permissions & syntax
    nvrm_snap = snapshot.get("nvrm610_conf") or {}
    if not nvrm_snap.get("exists"):
        checks.append(
            _mk_check(
                "nvrm610_conf",
                "config",
                STATUS_WARN,
                f"nvrm610.conf not found at {nvrm_snap.get('path', DEFAULT_NVRM_CONF_PATH)}",
                {"exists": False, "path": nvrm_snap.get("path", DEFAULT_NVRM_CONF_PATH)},
            )
        )
    elif not nvrm_snap.get("readable") or nvrm_snap.get("content") is None:
        checks.append(
            _mk_check(
                "nvrm610_conf",
                "config",
                STATUS_FAIL,
                f"nvrm610.conf unreadable: {nvrm_snap.get('error', 'unknown error')}",
                {"exists": True, "readable": False},
            )
        )
    else:
        res = validate_nvrm610_conf(nvrm_snap["content"])
        perm_bad = bool(nvrm_snap.get("group_or_world_writable"))
        if not res["valid"]:
            st = STATUS_FAIL
            summ = "nvrm610.conf invalid: " + "; ".join(res["errors"])
        elif perm_bad:
            st = STATUS_FAIL
            summ = f"nvrm610.conf is group/world writable (mode {nvrm_snap.get('mode_octal')})"
        elif res["warnings"]:
            st = STATUS_WARN
            summ = f"nvrm610.conf valid ({res['knob_count']} knobs) with warnings: " + "; ".join(res["warnings"])
        else:
            st = STATUS_PASS
            summ = f"nvrm610.conf valid ({res['knob_count']} knobs, Wave32 interlock intact)"
        checks.append(
            _mk_check(
                "nvrm610_conf",
                "config",
                st,
                summ,
                {
                    "path": nvrm_snap.get("path", DEFAULT_NVRM_CONF_PATH),
                    "mode_octal": nvrm_snap.get("mode_octal"),
                    "group_or_world_writable": perm_bad,
                    "knob_count": res["knob_count"],
                    "errors": res["errors"],
                    "warnings": res["warnings"],
                },
            )
        )

    # 5b. app-profiles.conf presence, permissions & syntax
    prof_snap = snapshot.get("app_profiles_conf") or {}
    if not prof_snap.get("exists"):
        checks.append(
            _mk_check(
                "app_profiles_conf",
                "config",
                STATUS_PASS,
                f"app-profiles.conf absent (optional; default profile active)",
                {"exists": False, "path": prof_snap.get("path", DEFAULT_APP_PROFILES_PATH)},
            )
        )
    elif not prof_snap.get("readable") or prof_snap.get("content") is None:
        checks.append(
            _mk_check(
                "app_profiles_conf",
                "config",
                STATUS_FAIL,
                f"app-profiles.conf unreadable: {prof_snap.get('error', 'unknown error')}",
                {"exists": True, "readable": False},
            )
        )
    else:
        res = validate_app_profiles_conf(prof_snap["content"])
        perm_bad = bool(prof_snap.get("group_or_world_writable"))
        if not res["valid"]:
            st = STATUS_FAIL
            summ = "app-profiles.conf invalid: " + "; ".join(res["errors"])
        elif perm_bad:
            st = STATUS_FAIL
            summ = f"app-profiles.conf is group/world writable (mode {prof_snap.get('mode_octal')})"
        elif res["warnings"]:
            st = STATUS_WARN
            summ = (
                f"app-profiles.conf valid ({res['profile_count']} profiles, {res['rule_count']} rules) "
                "with warnings: " + "; ".join(res["warnings"])
            )
        else:
            st = STATUS_PASS
            summ = f"app-profiles.conf valid ({res['profile_count']} profiles, {res['rule_count']} rules)"
        checks.append(
            _mk_check(
                "app_profiles_conf",
                "config",
                st,
                summ,
                {
                    "path": prof_snap.get("path", DEFAULT_APP_PROFILES_PATH),
                    "mode_octal": prof_snap.get("mode_octal"),
                    "group_or_world_writable": perm_bad,
                    "profile_count": res["profile_count"],
                    "rule_count": res["rule_count"],
                    "profiles": res["profiles"],
                    "errors": res["errors"],
                    "warnings": res["warnings"],
                },
            )
        )

    # 6. Optional read-only NVMTLDriver.bundle verification
    bundle_snap = snapshot.get("bundle")
    if isinstance(bundle_snap, dict):
        if not bundle_snap.get("exists"):
            b_status = STATUS_WARN
            b_summary = f"NVMTLDriver.bundle not present at {bundle_snap.get('path', DEFAULT_BUNDLE_PATH)}"
        elif bundle_snap.get("codesign_ok") is False:
            b_status = STATUS_FAIL
            b_summary = f"NVMTLDriver.bundle codesign verification failed: {bundle_snap.get('codesign_detail')}"
        elif bundle_snap.get("otool_ok") is False:
            b_status = STATUS_WARN
            b_summary = "NVMTLDriver.bundle codesign OK, but otool -L failed"
        else:
            b_status = STATUS_PASS
            b_summary = (
                f"NVMTLDriver.bundle codesign valid "
                f"(linked_libs={bundle_snap.get('linked_lib_count')})"
            )
        checks.append(
            _mk_check("nvmtl_bundle", "bundle", b_status, b_summary, bundle_snap)
        )

    counts = {
        STATUS_PASS: sum(1 for c in checks if c["status"] == STATUS_PASS),
        STATUS_WARN: sum(1 for c in checks if c["status"] == STATUS_WARN),
        STATUS_FAIL: sum(1 for c in checks if c["status"] == STATUS_FAIL),
    }
    if counts[STATUS_FAIL] > 0:
        overall = STATUS_FAIL
    elif counts[STATUS_WARN] > 0:
        overall = STATUS_WARN
    else:
        overall = STATUS_PASS

    return {
        "schema": SCHEMA_VERSION,
        "generated_at_utc": _dt.datetime.now(_dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "source": snapshot.get("source", "unknown"),
        "read_only": True,
        "overall": overall,
        "counts": counts,
        "checks": checks,
    }


def format_human_report(report: Dict[str, Any]) -> str:
    """Format a concise human-readable PASS/WARN/FAIL report."""
    lines = [
        f"NullArc Read-Only Health Check ({report['source']}) — OVERALL: {report['overall']}",
        f"Summary: {report['counts']['PASS']} PASS, {report['counts']['WARN']} WARN, {report['counts']['FAIL']} FAIL",
        "-" * 72,
    ]
    for chk in report["checks"]:
        lines.append(f"[{chk['status']:4s}] {chk['id']:20s} {chk['summary']}")
    return "\n".join(lines) + "\n"


def format_markdown_report(report: Dict[str, Any]) -> str:
    """Format a clean Markdown health report table."""
    lines = [
        f"# NullArc Read-Only Health Check — **{report['overall']}**",
        "",
        f"- **Source:** `{report['source']}` (read-only: `{report['read_only']}`)",
        f"- **Counts:** `{report['counts']['PASS']}` PASS / `{report['counts']['WARN']}` WARN / `{report['counts']['FAIL']}` FAIL",
        "",
        "| Check | Category | Status | Summary |",
        "|---|---|---|---|",
    ]
    for chk in report["checks"]:
        summary_escaped = chk["summary"].replace("|", "\\|")
        lines.append(f"| `{chk['id']}` | `{chk['category']}` | **{chk['status']}** | {summary_escaped} |")
    return "\n".join(lines) + "\n"


def compute_exit_code(report: Dict[str, Any], strict: bool = False) -> int:
    """Exit 0 on PASS (or WARN unless --strict), 1 on FAIL, 2 on WARN with --strict."""
    overall = report["overall"]
    if overall == STATUS_FAIL:
        return 1
    if overall == STATUS_WARN and strict:
        return 2
    return 0


def parse_args(argv: Optional[List[str]] = None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(
        description="NullArc strictly read-only driver health diagnostic & gate (zero writes, zero GPU submits)."
    )
    ap.add_argument(
        "--mock-json",
        metavar="PATH",
        help="Evaluate an offline JSON snapshot fixture instead of querying the live host.",
    )
    ap.add_argument(
        "--nvrm-conf",
        default=DEFAULT_NVRM_CONF_PATH,
        help=f"Override nvrm610.conf path for live inspection (default: {DEFAULT_NVRM_CONF_PATH}).",
    )
    ap.add_argument(
        "--app-profiles",
        default=DEFAULT_APP_PROFILES_PATH,
        help=f"Override app-profiles.conf path for live inspection (default: {DEFAULT_APP_PROFILES_PATH}).",
    )
    ap.add_argument(
        "--bundle",
        default=DEFAULT_BUNDLE_PATH,
        help="Override NVMTLDriver.bundle path for live read-only codesign/otool inspection.",
    )
    ap.add_argument(
        "--skip-bundle",
        action="store_true",
        help="Skip read-only NVMTLDriver.bundle codesign/otool inspection in live mode.",
    )
    ap.add_argument(
        "--json",
        action="store_true",
        help="Print structured JSON report to stdout.",
    )
    ap.add_argument(
        "--json-out",
        metavar="PATH",
        help="Write structured JSON report to PATH.",
    )
    ap.add_argument(
        "--markdown-out",
        metavar="PATH",
        help="Write Markdown summary table to PATH.",
    )
    ap.add_argument(
        "--strict",
        action="store_true",
        help="Exit non-zero (2) if any check returns WARN.",
    )
    return ap.parse_args(argv)


def main(argv: Optional[List[str]] = None) -> int:
    args = parse_args(argv)

    if args.mock_json:
        try:
            raw = Path(args.mock_json).read_text(encoding="utf-8")
            snapshot = json.loads(raw)
            if not isinstance(snapshot, dict):
                raise ValueError("mock fixture root must be a JSON object")
            snapshot.setdefault("source", f"mock:{Path(args.mock_json).name}")
        except (OSError, ValueError) as exc:
            sys.stderr.write(f"error: failed to load --mock-json: {exc}\n")
            return 2
    else:
        snapshot = collect_live_snapshot(
            nvrm_conf_path=args.nvrm_conf,
            app_profiles_path=args.app_profiles,
            bundle_path=args.bundle,
            skip_bundle=args.skip_bundle,
        )

    report = evaluate_health(snapshot)

    if args.json_out:
        out_path = Path(args.json_out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(report, indent=2, sort_keys=False) + "\n", encoding="utf-8")

    if args.markdown_out:
        md_path = Path(args.markdown_out)
        md_path.parent.mkdir(parents=True, exist_ok=True)
        md_path.write_text(format_markdown_report(report), encoding="utf-8")

    if args.json:
        sys.stdout.write(json.dumps(report, indent=2, sort_keys=False) + "\n")
    else:
        sys.stdout.write(format_human_report(report))

    return compute_exit_code(report, strict=args.strict)


if __name__ == "__main__":
    sys.exit(main())
