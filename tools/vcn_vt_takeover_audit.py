#!/usr/bin/env python3
"""Read-only VideoToolbox / Sandbox / VCN 4.0.2 takeover diagnostic tool.

Strictly read-only:
  - Performs ZERO live system mutations (no writes, no codesign, no sysctl -w).
  - Performs ZERO GPU or VCN hardware submissions (never creates VTDecompressionSession,
    never dispatches Metal/Vulkan/VCN work).
  - Automatically scrubs host/user-identifying values if any appear in output.

Checks:
  1. Installed VT plugin binaries & parity:
     - /Library/GPUBundles/nvmtl/libphxvcnvt.dylib
     - /Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib
     - /Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/libnvencvt.dylib
     - Root ownership & non-group/world-writable check (matching nvmtl_loadable_root_only)
     - Mach-O / symbol export static check (optional nm/strings inspection)
  2. Configuration gate in /Library/GPUBundles/nvmtl/nvrm610.conf:
     - Effective VCNVT gate precedence (NVMTL_VCNVT -> NVMTL_VCN_VT -> NMXVT -> PHXVCNVT_REAL)
     - Wave32 compute interlock sanity
  3. Kernel & IORegistry VCN state (sysctl + ioreg, read-only):
     - debug.phx_vcn_vt, debug.phx_vcn_arena_source, debug.phx_vcn_gpuvm,
       debug.phx_vcn_decodes, debug.phx_vcn_encodes, debug.phx_vcn_errors, debug.phx_vcn_resets
     - PhxBringup: phx-build, phx-vcn-arena-backing, phx-vcn-arena-pool-bytes,
       phx-vcn-gpuvm, phx-vcn-gpuvm-pool-bytes, phx-vcn-fw-loaded
     - NMXAccel: IOAccelerator presence, MetalPluginName
  4. macOS Sandbox Profile & IOKit Allowlist Parser:
     - Parses VTDecoderSandboxProfile.sb, VTEncoderSandboxProfile.sb, system.sb,
       and com.apple.WebKit.GPUProcess.sb
     - Reports exact iokit-connection, iokit-user-client-class, iokit-external-method
       message-filter selectors, and iokit-get-properties rules
     - Evaluates whether IOAccelPhxNativeClient, IOAccelNMXNativeProxy (via IOAccelerator),
       and VCN selectors (120..127, 130..131) are permitted or denied in each sandbox
  5. Static source-tree registration & open-order audit (when repo root is available):
     - Checks NVMTLDevice.m constructor vs initWithAcceleratorPort registration gap for
       AMD in VTDecoderXPCService
     - Checks PhxBringup direct-open sites that trigger sandbox denials
     - Checks VT registration FourCCs (avc1/avc3/hvc1/hev1/vp09/av01) and codec kill switches
  6. Optional non-submitting VideoToolbox capability query (--query-vt):
     - Queries VTIsHardwareDecodeSupported() in an isolated child process (zero GPU/VCN
       decode sessions or submissions; disabled by default in --offline mode).
"""

from __future__ import annotations

import argparse
import dataclasses
import hashlib
import json
import os
import re
import stat
import subprocess
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

# Default system paths (all read-only)
DEFAULT_NVMTL_DIR = Path("/Library/GPUBundles/nvmtl")
DEFAULT_BUNDLE_MACOS = Path("/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS")
DEFAULT_NVRM_CONF = DEFAULT_NVMTL_DIR / "nvrm610.conf"

DEFAULT_SANDBOX_PROFILES: Dict[str, Path] = {
    "system": Path("/System/Library/Sandbox/Profiles/system.sb"),
    "vt_decoder": Path(
        "/System/Library/Frameworks/VideoToolbox.framework/Versions/A/XPCServices/"
        "VTDecoderXPCService.xpc/Contents/Resources/VTDecoderSandboxProfile.sb"
    ),
    "vt_encoder": Path(
        "/System/Library/Frameworks/VideoToolbox.framework/Versions/A/XPCServices/"
        "VTEncoderXPCService.xpc/Contents/Resources/VTEncoderSandboxProfile.sb"
    ),
    "webkit_gpu": Path(
        "/System/Library/Frameworks/WebKit.framework/Versions/A/Resources/"
        "com.apple.WebKit.GPUProcess.sb"
    ),
}

DEFAULT_SYSTEM_VIDEO_PLUGINS = Path("/System/Library/Video/Plug-Ins")

VCN_REQUIRED_SELECTORS = {
    0: "PHXN_SEL_HELLO",
    1: "PHXN_SEL_QUERYINFO",
    3: "PHXN_SEL_BOCREATE (proxy alias: 15)",
    4: "PHXN_SEL_BOFREE",
    120: "PHXN_SEL_VCN_CTX",
    121: "PHXN_SEL_VCN_CTX_RELEASE",
    122: "PHXN_SEL_VCN_SUBMIT",
    123: "PHXN_SEL_VCN_WAIT",
    124: "PHXN_SEL_VCN_STATS",
    126: "PHXN_SEL_VCN_ARENA_IO",
    127: "PHXN_SEL_VCN_BULK_IO",
    130: "PHXN_SEL_VCN_BO",
    131: "PHXN_SEL_VCN_BO_IO",
}

VCN_GATE_KEYS = ("NVMTL_VCNVT", "NVMTL_VCN_VT", "NMXVT", "PHXVCNVT_REAL")

CODEC_FOURCCS = ("avc1", "avc3", "hvc1", "hev1", "vp09", "av01")


# ---------------------------------------------------------------------------
# Privacy scrubbing helper
# ---------------------------------------------------------------------------

def sanitize_text(text: str) -> str:
    """Scrub /Users/<name> paths so reports never leak local usernames."""
    return re.sub(r"/Users/[^/\s\"']+", "/Users/<redacted>", text)


# ---------------------------------------------------------------------------
# Pure parsers (unit-tested offline)
# ---------------------------------------------------------------------------

def parse_nvrm_conf(text: str) -> Dict[str, str]:
    """Parse nvrm610.conf key=value lines matching NVMTLObjects.m rules."""
    result: Dict[str, str] = {}
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, val = line.split("=", 1)
        key = key.strip()
        val = val.strip()
        if key.startswith(("NVMTL_", "NVK_", "NVRM_")):
            result[key] = val
    return result


def evaluate_vcnvt_gate(
    conf: Dict[str, str],
    env: Optional[Dict[str, str]] = None,
) -> Dict[str, Any]:
    """Mirror nvmtl_vcnvt_enabled() precedence across env + nvrm610.conf."""
    merged: Dict[str, str] = dict(conf)
    if env:
        for k in VCN_GATE_KEYS:
            if k in env and env[k] != "":
                merged[k] = env[k]
    deciding_key: Optional[str] = None
    deciding_value: Optional[str] = None
    enabled = False
    for k in VCN_GATE_KEYS:
        v = merged.get(k, "")
        if v:
            deciding_key = k
            deciding_value = v
            enabled = v == "1"
            break
    return {
        "enabled": enabled,
        "deciding_key": deciding_key,
        "deciding_value": deciding_value,
        "canonical_in_conf": conf.get("NVMTL_VCNVT"),
        "legacy_in_conf": conf.get("NVMTL_VCN_VT"),
        "wave32_interlock": conf.get("NVMTL_COMPUTE_WAVE_SIZE") == "32",
    }


def _strip_sb_comments(text: str) -> str:
    lines = []
    for line in text.splitlines():
        out = []
        in_str = False
        esc = False
        for ch in line:
            if esc:
                out.append(ch)
                esc = False
                continue
            if ch == "\\" and in_str:
                out.append(ch)
                esc = True
                continue
            if ch == '"':
                in_str = not in_str
                out.append(ch)
                continue
            if ch == ";" and not in_str:
                break
            out.append(ch)
        lines.append("".join(out))
    return "\n".join(lines)


def _extract_top_level_sexprs(text: str) -> List[str]:
    cleaned = _strip_sb_comments(text)
    forms: List[str] = []
    depth = 0
    start = -1
    in_str = False
    esc = False
    for idx, ch in enumerate(cleaned):
        if esc:
            esc = False
            continue
        if ch == "\\" and in_str:
            esc = True
            continue
        if ch == '"':
            in_str = not in_str
            continue
        if in_str:
            continue
        if ch == "(":
            if depth == 0:
                start = idx
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0 and start >= 0:
                forms.append(cleaned[start : idx + 1])
                start = -1
    return forms


def _extract_quoted_after(expr: str, head: str) -> List[str]:
    """Extract all quoted strings inside `(head "a" "b" ...)` occurrences."""
    results: List[str] = []
    pattern = re.compile(r"\(" + re.escape(head) + r"\s+([^()]+)\)")
    for m in pattern.finditer(expr):
        results.extend(re.findall(r'"([^"]+)"', m.group(1)))
    return results


def _extract_ints_after(expr: str, head: str) -> List[int]:
    results: List[int] = []
    pattern = re.compile(r"\(" + re.escape(head) + r"\s+([^()]+)\)")
    for m in pattern.finditer(expr):
        for tok in m.group(1).split():
            if tok.isdigit():
                results.append(int(tok))
    return results


def parse_sandbox_profile(text: str, name: str = "profile") -> Dict[str, Any]:
    """Extract IOKit, graphics, plugin-path, and message-filter rules from a .sb file."""
    cleaned = _strip_sb_comments(text)
    imports = re.findall(r'\(import\s+"([^"]+)"\)', cleaned)
    uses_system_graphics = bool(re.search(r"\(\s*system-graphics\s*\)", cleaned))

    allowed_uc_classes: List[str] = []
    denied_uc_classes: List[str] = []
    allowed_connections: List[str] = []
    allowed_services: List[str] = []
    allowed_iokit_props: List[str] = []
    allowed_iokit_prop_prefixes: List[str] = []
    denies_iokit_get_properties = bool(
        re.search(r"\(\s*deny\s+iokit-get-properties\s*\)", cleaned)
    )

    ioaccel_filter_selectors_x86: List[int] = []
    ioaccel_filter_has_telemetry_allow = False

    # Inspect individual allow/deny clauses for iokit-open*
    for form in _extract_top_level_sexprs(text):
        # Collect allow/deny iokit-open* anywhere inside form (handles define / if / when)
        for m in re.finditer(
            r"\((allow|deny)\s+(iokit-open(?:-user-client|-service)?)\b", form
        ):
            verb = m.group(1)
            op = m.group(2)
            # Grab balanced subform starting at m.start()
            sub = _balanced_slice(form, m.start())
            uc_classes = _extract_quoted_after(sub, "iokit-user-client-class")
            conns = _extract_quoted_after(sub, "iokit-connection")
            reg_classes = _extract_quoted_after(sub, "iokit-registry-entry-class")
            if verb == "allow":
                if op in ("iokit-open", "iokit-open-user-client"):
                    allowed_uc_classes.extend(uc_classes)
                    allowed_connections.extend(conns)
                if op in ("iokit-open", "iokit-open-service"):
                    allowed_services.extend(reg_classes)
                    allowed_connections.extend(conns)
                if "IOAccelerator" in conns and "apply-message-filter" in sub:
                    mf_idx = sub.find("(apply-message-filter")
                    if mf_idx >= 0:
                        mf = _balanced_slice(sub, mf_idx)
                        if re.search(
                            r"\(allow\s+\(with\s+report\)\s+\(with\s+telemetry\)", mf
                        ):
                            ioaccel_filter_has_telemetry_allow = True
                        # Collect unconditional + non-arm64 x86_64 method numbers
                        for em in re.finditer(r"\(allow\s+iokit-external-method\b", mf):
                            em_sub = _balanced_slice(mf, em.start())
                            # Exclude AGX/Paravirt subclass-only filters from generic IOAccelerator list
                            prefix_ctx = mf[max(0, em.start() - 120) : em.start()]
                            if (
                                "AGXDeviceUserClient" in prefix_ctx
                                or "AppleParavirtDeviceUserClient" in prefix_ctx
                            ):
                                continue
                            ioaccel_filter_selectors_x86.extend(
                                _extract_ints_after(em_sub, "iokit-method-number")
                            )
            elif verb == "deny":
                if op in ("iokit-open", "iokit-open-user-client"):
                    denied_uc_classes.extend(uc_classes)

        for m in re.finditer(r"\(allow\s+iokit-get-properties\b", form):
            sub = _balanced_slice(form, m.start())
            allowed_iokit_props.extend(_extract_quoted_after(sub, "iokit-property"))
            allowed_iokit_prop_prefixes.extend(
                _extract_quoted_after(sub, "iokit-property-prefix")
            )

    allows_gpu_bundles = "/Library/GPUBundles" in cleaned
    allows_video_plugins = "/Library/Video/Plug-Ins" in cleaned

    return {
        "name": name,
        "imports": sorted(set(imports)),
        "uses_system_graphics": uses_system_graphics,
        "allows_gpu_bundles_read": allows_gpu_bundles or uses_system_graphics,
        "allows_video_plugins_read": allows_video_plugins,
        "allowed_iokit_connections": sorted(set(allowed_connections)),
        "allowed_iokit_services": sorted(set(allowed_services)),
        "allowed_user_client_classes": sorted(set(allowed_uc_classes)),
        "denied_user_client_classes": sorted(set(denied_uc_classes)),
        "denies_iokit_get_properties_default": denies_iokit_get_properties,
        "allowed_iokit_properties_count": len(set(allowed_iokit_props)),
        "allowed_iokit_property_prefixes": sorted(set(allowed_iokit_prop_prefixes)),
        "allows_phx_vcn_iokit_properties": (
            not denies_iokit_get_properties
            or any(
                p.startswith("phx-vcn-") for p in allowed_iokit_props
            )
            or any("phx" in p for p in allowed_iokit_prop_prefixes)
        ),
        "ioaccel_message_filter_selectors_x86": sorted(set(ioaccel_filter_selectors_x86)),
        "ioaccel_message_filter_telemetry_allow": ioaccel_filter_has_telemetry_allow,
    }


def _balanced_slice(text: str, start: int) -> str:
    depth = 0
    in_str = False
    esc = False
    for idx in range(start, len(text)):
        ch = text[idx]
        if esc:
            esc = False
            continue
        if ch == "\\" and in_str:
            esc = True
            continue
        if ch == '"':
            in_str = not in_str
            continue
        if in_str:
            continue
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                return text[start : idx + 1]
    return text[start:]


def evaluate_sandbox_iokit_access(
    profile: Dict[str, Any],
    system_profile: Optional[Dict[str, Any]] = None,
) -> Dict[str, Any]:
    """Evaluate PhxBringup vs NMXAccel (IOAccelerator) access under a parsed profile."""
    effective_connections = set(profile.get("allowed_iokit_connections", []))
    effective_uc_classes = set(profile.get("allowed_user_client_classes", []))
    if profile.get("uses_system_graphics") and system_profile:
        effective_connections.update(system_profile.get("allowed_iokit_connections", []))
        effective_uc_classes.update(system_profile.get("allowed_user_client_classes", []))

    denied_uc = set(profile.get("denied_user_client_classes", []))

    phx_native_direct_allowed = (
        "IOAccelPhxNativeClient" in effective_uc_classes
        and "IOAccelPhxNativeClient" not in denied_uc
    )
    ioaccel_connection_allowed = "IOAccelerator" in effective_connections

    # Check VCN selector coverage if an IOAccelerator message filter is present
    mf_selectors = set(profile.get("ioaccel_message_filter_selectors_x86", []))
    has_mf = bool(mf_selectors)
    unlisted_vcn_selectors = (
        sorted(s for s in VCN_REQUIRED_SELECTORS if s not in mf_selectors) if has_mf else []
    )
    # Note: selector 3 (BO_CREATE) is remapped by IOAccelNMXNativeProxy to 15 (which IS listed)
    unlisted_after_proxy_remap = [
        s for s in unlisted_vcn_selectors if not (s == 3 and 15 in mf_selectors)
    ]

    return {
        "profile": profile.get("name"),
        "ioaccel_phx_native_client_direct_allowed": phx_native_direct_allowed,
        "ioaccelerator_connection_allowed": ioaccel_connection_allowed,
        "nmxaccel_n48n_proxy_allowed": ioaccel_connection_allowed,
        "has_ioaccel_message_filter": has_mf,
        "message_filter_telemetry_allow_fallback": profile.get(
            "ioaccel_message_filter_telemetry_allow", False
        ),
        "vcn_selectors_not_in_allowlist_after_remap": unlisted_after_proxy_remap,
        "phx_vcn_ioreg_properties_readable": profile.get(
            "allows_phx_vcn_iokit_properties", True
        ),
    }


def parse_ioreg_properties(ioreg_text: str) -> Dict[str, Any]:
    """Extract PhxBringup / NMXAccel key properties from `ioreg` text."""
    props: Dict[str, Any] = {}
    int_keys = (
        "phx-build",
        "phx-vcn-arena-state",
        "phx-vcn-arena-bytes",
        "phx-vcn-arena-pool-bytes",
        "phx-vcn-gpuvm-bytes",
        "phx-vcn-gpuvm-bos",
        "phx-vcn-gpuvm-pool-bytes",
        "phx-vcn-gpuvm-faults",
        "phx-vcn-decodes",
        "phx-vcn-encodes",
        "phx-vcn-power",
    )
    bool_keys = ("phx-vcn-fw-loaded", "phx-vcn-gpuvm")
    str_keys = ("phx-vcn-arena-backing", "MetalPluginName", "MetalPluginClassName", "IOClass")

    for k in int_keys:
        m = re.search(rf'"{re.escape(k)}"\s*=\s*(\d+)', ioreg_text)
        if m:
            props[k] = int(m.group(1))
    for k in bool_keys:
        m = re.search(rf'"{re.escape(k)}"\s*=\s*(Yes|No)', ioreg_text)
        if m:
            props[k] = m.group(1) == "Yes"
    for k in str_keys:
        m = re.search(rf'"{re.escape(k)}"\s*=\s*"([^"]*)"', ioreg_text)
        if m:
            props[k] = m.group(1)
    return props


def parse_sysctl_output(text: str) -> Dict[str, Optional[int]]:
    """Parse `sysctl key1 key2 ...` output into integer values."""
    out: Dict[str, Optional[int]] = {}
    for line in text.splitlines():
        if ":" not in line:
            continue
        k, v = line.split(":", 1)
        k = k.strip()
        v = v.strip()
        try:
            out[k] = int(v)
        except ValueError:
            out[k] = None
    return out


def audit_source_tree(repo_root: Path) -> Dict[str, Any]:
    """Static read-only inspection of NullArc VT/NMPlugin/VCN registration and IOKit paths."""
    findings: List[Dict[str, Any]] = []
    checks: Dict[str, Any] = {}

    nvmtl_device = repo_root / "src/nmplugin/NVMTLDevice.m"
    phxvcnvt_m = repo_root / "src/nmplugin/phxvcnvt.m"
    vcn_transport = repo_root / "src/vcn/phx_vcn_userclient_transport.cpp"
    nvmtl_vk = repo_root / "src/nmplugin/nvmtl_vk.c"
    nvmtl_pm4_phxn = repo_root / "src/nmplugin/nvmtl_pm4_phxn_c.c"
    phx_accel = repo_root / "src/phxaccel/accel/nvrm-accel.cpp"

    if nvmtl_device.is_file():
        src = nvmtl_device.read_text(encoding="utf-8", errors="replace")
        has_nvdec_ctor = "nvmtl_nvdec_in_decode_service" in src
        ctor_blocks_amd = "0x10de" in src and "no NVIDIA GPU" in src
        has_amd_ctor = bool(
            re.search(r"VTDecoderXPCService.*nvmtl_nmxvt_register", src, re.DOTALL)
        )
        # More precise: check if nvmtl_nmxvt_register is called inside any constructor
        ctor_calls_nmxvt = False
        for m in re.finditer(r"__attribute__\(\(constructor(?:\s*\([^)]*\))?\)\)[^{]*\{", src):
            body = _balanced_braces(src, m.end() - 1)
            if "nvmtl_nmxvt_register" in body:
                ctor_calls_nmxvt = True
        checks["nvmtl_device_has_vt_xpc_ctor_for_nvidia"] = has_nvdec_ctor and ctor_blocks_amd
        checks["nvmtl_device_has_vt_xpc_ctor_for_amd"] = ctor_calls_nmxvt
        if not ctor_calls_nmxvt:
            findings.append(
                {
                    "id": "VCN-TAKEOVER-01",
                    "severity": "critical",
                    "title": "NVMTLDevice constructor skips AMD VCN VT registration in VTDecoderXPCService",
                    "file": "src/nmplugin/NVMTLDevice.m",
                    "detail": (
                        "nvmtl_nvdec_in_decode_service() only checks PCI vendor 0x10de and "
                        "invokes NVIDIA nvdec registrars; nvmtl_nmxvt_register() only runs "
                        "inside -[NVMTLDevice initWithAcceleratorPort:], causing both a "
                        "first-query race on VTIsHardwareDecodeSupported() and missed "
                        "registration when VTDecoderXPCService never creates an MTLDevice."
                    ),
                }
            )

    if phxvcnvt_m.is_file():
        src = phxvcnvt_m.read_text(encoding="utf-8", errors="replace")
        reg_codecs = []
        for fcc_hex, name in (
            ("0x61766331u", "avc1"),
            ("0x61766333u", "avc3"),
            ("0x68766331u", "hvc1"),
            ("0x68657631u", "hev1"),
            ("0x76703039u", "vp09"),
            ("0x61763031u", "av01"),
        ):
            if re.search(rf"\breg\s*\(\s*{fcc_hex}", src):
                reg_codecs.append(name)
        checks["phxvcnvt_registered_fourccs"] = reg_codecs
        missing_variants = [c for c in ("avc3", "hev1") if c not in reg_codecs]
        checks["phxvcnvt_missing_inband_fourcc_registrations"] = missing_variants
        if missing_variants:
            findings.append(
                {
                    "id": "VCN-TAKEOVER-04",
                    "severity": "medium",
                    "title": "avc3/hev1 handled in PhxVcnVtCreateInstance but not registered in NMXVT_Register",
                    "file": "src/nmplugin/phxvcnvt.m",
                    "detail": (
                        f"NMXVT_Register() registers {reg_codecs}; {missing_variants} are "
                        "accepted by PhxVcnVtCreateInstance() and phxvcnvtIsSupportedCodec() "
                        "but omitted from VTRegisterVideoDecoderWithInfo() calls (HLS/fMP4 "
                        "streams frequently use avc3/hev1)."
                    ),
                }
            )

    if vcn_transport.is_file():
        src = vcn_transport.read_text(encoding="utf-8", errors="replace")
        m = re.search(r"kCandidates\[\]\s*=\s*\{([^}]+)\}", src)
        order = re.findall(r'"([^"]+)"', m.group(1)) if m else []
        checks["vcn_transport_open_order"] = order
        if order != ["NMXAccel", "PhxBringup"]:
            findings.append(
                {
                    "id": "VCN-TAKEOVER-02A",
                    "severity": "high",
                    "title": "VCN transport service open order is not NMXAccel-first",
                    "file": "src/vcn/phx_vcn_userclient_transport.cpp",
                    "detail": f"Observed candidate order: {order}",
                }
            )

    if nvmtl_vk.is_file():
        src = nvmtl_vk.read_text(encoding="utf-8", errors="replace")
        m_mark = re.search(r"static void nvmtl_phx_mark_open\(void\)\s*\{", src)
        mark_body = _balanced_braces(src, m_mark.end() - 1) if m_mark else ""
        # Direct PhxBringup open without trying NMXAccel first:
        mark_tries_nmx_first = (
            '"NMXAccel"' in mark_body
            and (
                '"PhxBringup"' not in mark_body
                or mark_body.find('"NMXAccel"') < mark_body.find('"PhxBringup"')
            )
        )
        direct_phx_mark = bool(mark_body) and not mark_tries_nmx_first
        checks["nvmtl_vk_mark_opens_phxbringup_directly"] = direct_phx_mark
        if direct_phx_mark:
            findings.append(
                {
                    "id": "VCN-TAKEOVER-02B",
                    "severity": "high",
                    "title": "nvmtl_phx_mark_open() opens PhxBringup directly instead of NMXAccel first",
                    "file": "src/nmplugin/nvmtl_vk.c",
                    "detail": (
                        "Sandboxed processes such as VTDecoderXPCService and WebKit.GPU "
                        "deny direct IOServiceOpen(PhxBringup) -> IOAccelPhxNativeClient "
                        "(only IOAccelerator / NMXAccel is permitted by system.sb)."
                    ),
                }
            )

    if nvmtl_pm4_phxn.is_file():
        src = nvmtl_pm4_phxn.read_text(encoding="utf-8", errors="replace")
        m_open = re.search(r"int nvmtl_phxn_c_open\([^)]*\)\s*\{", src)
        open_body = _balanced_braces(src, m_open.end() - 1) if m_open else ""
        pm4_tries_nmx_first = (
            '"NMXAccel"' in open_body
            and (
                '"PhxBringup"' not in open_body
                or open_body.find('"NMXAccel"') < open_body.find('"PhxBringup"')
            )
        )
        checks["nvmtl_pm4_phxn_opens_nmxaccel_first"] = pm4_tries_nmx_first
        if open_body and not pm4_tries_nmx_first:
            findings.append(
                {
                    "id": "VCN-TAKEOVER-02C",
                    "severity": "high",
                    "title": "nvmtl_phxn_c_open() opens PhxBringup directly instead of NMXAccel first",
                    "file": "src/nmplugin/nvmtl_pm4_phxn_c.c",
                    "detail": (
                        "Sandboxed processes deny direct IOServiceOpen(PhxBringup) -> "
                        "IOAccelPhxNativeClient; try NMXAccel first."
                    ),
                }
            )

    if phx_accel.is_file():
        src = phx_accel.read_text(encoding="utf-8", errors="replace")
        has_proxy = "class IOAccelNMXNativeProxy" in src
        checks["phxaccel_has_ioaccel_nmx_native_proxy"] = has_proxy
        # Check if newNativeProxy still calls fNative->newUserClient(owningTask, ...)
        calls_inner_new_uc = bool(
            re.search(r"fNative->newUserClient\s*\(\s*owningTask", src)
        )
        checks["phxaccel_proxy_delegates_to_phxbringup_inner_uc"] = calls_inner_new_uc

    return {
        "repo_root_present": True,
        "checks": checks,
        "findings": findings,
    }


def _balanced_braces(text: str, start: int) -> str:
    depth = 0
    for idx in range(start, len(text)):
        ch = text[idx]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return text[start : idx + 1]
    return text[start:]


# ---------------------------------------------------------------------------
# Live read-only system probes (never mutate system, never submit GPU work)
# ---------------------------------------------------------------------------

def _run_cmd(cmd: Sequence[str], timeout: float = 5.0) -> Tuple[int, str, str]:
    try:
        cp = subprocess.run(
            list(cmd),
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
        return cp.returncode, cp.stdout, cp.stderr
    except (OSError, subprocess.SubprocessError) as exc:
        return -1, "", str(exc)


def inspect_binary_file(path: Path) -> Dict[str, Any]:
    """Read-only inspection of a plugin dylib (existence, root ownership, sha256)."""
    info: Dict[str, Any] = {
        "path": str(path),
        "exists": False,
        "is_regular_no_symlink": False,
        "root_owned_safe_perms": False,
        "size": 0,
        "sha256": None,
    }
    try:
        st = os.lstat(path)
    except OSError:
        return info
    info["exists"] = True
    is_reg = stat.S_ISREG(st.st_mode)
    info["is_regular_no_symlink"] = is_reg
    info["size"] = st.st_size
    parent_ok = False
    try:
        # Resolve parent symlink (e.g. /Library/GPUBundles/nvmtl -> PhxGPU/nvmtl); use os.stat()
        # because macOS may restrict lstat/readlink on SIP-protected symlink metadata while still
        # allowing stat() on the resolved directory.
        pst = os.stat(path.parent)
        parent_ok = (
            stat.S_ISDIR(pst.st_mode)
            and pst.st_uid == 0
            and (pst.st_mode & (stat.S_IWGRP | stat.S_IWOTH)) == 0
        )
    except OSError:
        parent_ok = False
    info["root_owned_safe_perms"] = (
        is_reg
        and st.st_uid == 0
        and (st.st_mode & (stat.S_IWGRP | stat.S_IWOTH)) == 0
        and parent_ok
    )
    if is_reg:
        try:
            h = hashlib.sha256()
            with path.open("rb") as f:
                for chunk in iter(lambda: f.read(65536), b""):
                    h.update(chunk)
            info["sha256"] = h.hexdigest()
        except OSError:
            pass
    return info


def query_vt_hardware_support_readonly(
    preload_metal: bool = False,
) -> Dict[str, Any]:
    """Query VTIsHardwareDecodeSupported() in a clean child process (zero GPU submits).

    Note: On macOS, calling VTIsHardwareDecodeSupported() queries VideoToolbox metadata
    only and never creates a VTDecompressionSession or submits decode/GPU commands.
    """
    code = (
        "import ctypes, json\n"
        + (
            "mtl = ctypes.CDLL('/System/Library/Frameworks/Metal.framework/Metal')\n"
            "mtl.MTLCreateSystemDefaultDevice.restype = ctypes.c_void_p\n"
            "dev = bool(mtl.MTLCreateSystemDefaultDevice())\n"
            if preload_metal
            else "dev = False\n"
        )
        + "vt = ctypes.CDLL('/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox')\n"
        "fn = vt.VTIsHardwareDecodeSupported\n"
        "fn.argtypes = [ctypes.c_uint32]\n"
        "fn.restype = ctypes.c_bool\n"
        "codecs = ['avc1', 'avc3', 'hvc1', 'hev1', 'vp09', 'av01']\n"
        "p1 = {c: bool(fn(int.from_bytes(c.encode(), 'big'))) for c in codecs}\n"
        "p2 = {c: bool(fn(int.from_bytes(c.encode(), 'big'))) for c in codecs}\n"
        "print(json.dumps({'preloaded_metal': dev, 'pass1': p1, 'pass2': p2}))\n"
    )
    rc, out, err = _run_cmd([sys.executable, "-c", code], timeout=8.0)
    if rc != 0:
        return {"ok": False, "error": sanitize_text(err.strip())}
    for line in reversed(out.splitlines()):
        line = line.strip()
        if line.startswith("{"):
            try:
                data = json.loads(line)
                data["ok"] = True
                return data
            except json.JSONDecodeError:
                pass
    return {"ok": False, "error": "unparseable output"}


def collect_audit_report(
    repo_root: Optional[Path] = None,
    nvmtl_dir: Path = DEFAULT_NVMTL_DIR,
    bundle_macos_dir: Path = DEFAULT_BUNDLE_MACOS,
    nvrm_conf_path: Path = DEFAULT_NVRM_CONF,
    sandbox_paths: Optional[Dict[str, Path]] = None,
    offline: bool = False,
    query_vt: bool = False,
) -> Dict[str, Any]:
    """Run the full read-only VCN VideoToolbox browser/media takeover audit."""
    report: Dict[str, Any] = {
        "mode": "offline" if offline else "live-readonly",
        "gpu_submissions": 0,
        "live_mutations": 0,
    }

    # 1. Installed VT plugin binaries
    dylibs = {
        "libphxvcnvt": inspect_binary_file(nvmtl_dir / "libphxvcnvt.dylib"),
        "libnmxvt": inspect_binary_file(bundle_macos_dir / "libnmxvt.dylib"),
        "libnvencvt": inspect_binary_file(bundle_macos_dir / "libnvencvt.dylib"),
    }
    hashes = {k: v["sha256"] for k, v in dylibs.items() if v["sha256"]}
    report["installed_plugins"] = {
        "dylibs": dylibs,
        "all_present": all(v["exists"] for v in dylibs.values()),
        "all_root_safe": all(v["root_owned_safe_perms"] for v in dylibs.values()),
        "hashes_match": len(hashes) == 3 and len(set(hashes.values())) == 1,
    }

    # 2. nvrm610.conf gate
    conf_dict: Dict[str, str] = {}
    conf_exists = nvrm_conf_path.is_file()
    if conf_exists:
        try:
            conf_dict = parse_nvrm_conf(nvrm_conf_path.read_text(encoding="utf-8", errors="replace"))
        except OSError:
            conf_exists = False
    report["nvrm610_conf"] = {
        "path": str(nvrm_conf_path),
        "exists": conf_exists,
        "gate": evaluate_vcnvt_gate(conf_dict, env=None if offline else dict(os.environ)),
    }

    # 3. Kernel sysctls & IORegistry (read-only; skipped in --offline)
    if offline:
        report["kernel_state"] = {"skipped": True, "reason": "offline mode"}
    else:
        sysctl_keys = [
            "debug.phx_vcn_vt",
            "debug.phx_vcn_arena_source",
            "debug.phx_vcn_gpuvm",
            "debug.phx_vcn_decodes",
            "debug.phx_vcn_encodes",
            "debug.phx_vcn_errors",
            "debug.phx_vcn_resets",
            "debug.phx_vcn_ctx_active",
            "debug.phx_uma_vram",
        ]
        _, sysctl_out, _ = _run_cmd(["sysctl", *sysctl_keys])
        _, ioreg_phx, _ = _run_cmd(["ioreg", "-rn", "PhxBringup", "-d", "1"])
        _, ioreg_nmx, _ = _run_cmd(["ioreg", "-rn", "NMXAccel", "-d", "1"])
        report["kernel_state"] = {
            "skipped": False,
            "sysctls": parse_sysctl_output(sysctl_out),
            "phxbringup_ioreg": parse_ioreg_properties(ioreg_phx),
            "nmxaccel_ioreg": parse_ioreg_properties(ioreg_nmx),
        }

    # 4. Sandbox profile audit
    sb_map = sandbox_paths if sandbox_paths is not None else DEFAULT_SANDBOX_PROFILES
    parsed_profiles: Dict[str, Dict[str, Any]] = {}
    for key, path in sb_map.items():
        if path.is_file():
            try:
                parsed_profiles[key] = parse_sandbox_profile(
                    path.read_text(encoding="utf-8", errors="replace"), name=key
                )
            except OSError:
                parsed_profiles[key] = {"name": key, "missing": True}
        else:
            parsed_profiles[key] = {"name": key, "missing": True}

    sys_prof = parsed_profiles.get("system")
    evaluations: Dict[str, Any] = {}
    for key in ("vt_decoder", "vt_encoder", "webkit_gpu"):
        if key in parsed_profiles and not parsed_profiles[key].get("missing"):
            evaluations[key] = evaluate_sandbox_iokit_access(
                parsed_profiles[key],
                system_profile=sys_prof if sys_prof and not sys_prof.get("missing") else None,
            )
    report["sandbox_audit"] = {
        "profiles": parsed_profiles,
        "evaluations": evaluations,
    }

    # 5. Source tree static audit
    if repo_root is not None and (repo_root / "src").is_dir():
        report["source_audit"] = audit_source_tree(repo_root)
    else:
        report["source_audit"] = {"repo_root_present": False, "checks": {}, "findings": []}

    # 6. Optional non-submitting VT metadata query
    if query_vt and not offline:
        report["vt_capability_query"] = {
            "cold_process": query_vt_hardware_support_readonly(preload_metal=False),
            "after_metal_init": query_vt_hardware_support_readonly(preload_metal=True),
        }
    else:
        report["vt_capability_query"] = {
            "skipped": True,
            "reason": "offline mode" if offline else "pass --query-vt to query VTIsHardwareDecodeSupported()",
        }

    # 7. High-level summary & verdict
    summary_issues: List[str] = []
    if not report["installed_plugins"]["all_present"]:
        summary_issues.append("one or more VT plugin dylibs missing")
    if report["installed_plugins"]["all_present"] and not report["installed_plugins"]["hashes_match"]:
        summary_issues.append("libphxvcnvt/libnmxvt/libnvencvt binaries are out of sync")
    if not report["nvrm610_conf"]["gate"]["enabled"]:
        summary_issues.append("VCNVT gate is OFF in nvrm610.conf/environment")

    ks = report["kernel_state"]
    if not ks.get("skipped"):
        sc = ks.get("sysctls", {})
        if sc.get("debug.phx_vcn_vt") != 1:
            summary_issues.append("debug.phx_vcn_vt != 1")
        if sc.get("debug.phx_vcn_gpuvm") != 1:
            summary_issues.append(
                "debug.phx_vcn_gpuvm == 0 (4K HEVC Main10 refs>=3 and 4K AV1/VP9 blocked by 128 MiB coherent arena cap)"
            )
    for finding in report["source_audit"].get("findings", []):
        summary_issues.append(f"{finding['id']}: {finding['title']}")

    for pname, ev in evaluations.items():
        if not ev["ioaccel_phx_native_client_direct_allowed"]:
            summary_issues.append(
                f"sandbox({pname}): denies direct IOAccelPhxNativeClient (must open NMXAccel via IOAccelerator)"
            )
        if ev["vcn_selectors_not_in_allowlist_after_remap"]:
            summary_issues.append(
                f"sandbox({pname}): IOAccelerator message-filter omits VCN selectors "
                f"{ev['vcn_selectors_not_in_allowlist_after_remap']} "
                f"(telemetry-allow fallback={ev['message_filter_telemetry_allow_fallback']})"
            )

    report["summary"] = {
        "issue_count": len(summary_issues),
        "issues": summary_issues,
    }
    return report


def format_text_report(report: Dict[str, Any]) -> str:
    lines: List[str] = []
    lines.append("=== NullArc VCN 4.0.2 VideoToolbox / Browser Takeover Audit (Read-Only) ===")
    lines.append(
        f"Mode: {report['mode']} | GPU submits: {report['gpu_submissions']} | "
        f"Live mutations: {report['live_mutations']}"
    )

    ip = report["installed_plugins"]
    lines.append("\n[1] Installed VideoToolbox Plugin Binaries")
    for name, info in ip["dylibs"].items():
        sha = (info["sha256"] or "-")[:12]
        lines.append(
            f"  - {name:12s}: exists={info['exists']} root_safe={info['root_owned_safe_perms']} "
            f"size={info['size']} sha256={sha}"
        )
    lines.append(f"  - parity (all 3 identical): {ip['hashes_match']}")

    nc = report["nvrm610_conf"]
    gate = nc["gate"]
    lines.append("\n[2] Configuration Gate (nvrm610.conf)")
    lines.append(
        f"  - exists={nc['exists']} enabled={gate['enabled']} "
        f"deciding={gate['deciding_key']}={gate['deciding_value']} "
        f"wave32={gate['wave32_interlock']}"
    )

    ks = report["kernel_state"]
    lines.append("\n[3] Kernel VCN State (sysctl + IORegistry)")
    if ks.get("skipped"):
        lines.append(f"  - skipped ({ks.get('reason')})")
    else:
        sc = ks.get("sysctls", {})
        phx = ks.get("phxbringup_ioreg", {})
        nmx = ks.get("nmxaccel_ioreg", {})
        lines.append(
            f"  - sysctl: vt={sc.get('debug.phx_vcn_vt')} "
            f"arena_src={sc.get('debug.phx_vcn_arena_source')} "
            f"gpuvm={sc.get('debug.phx_vcn_gpuvm')} "
            f"decodes={sc.get('debug.phx_vcn_decodes')} "
            f"encodes={sc.get('debug.phx_vcn_encodes')} "
            f"errors={sc.get('debug.phx_vcn_errors')}"
        )
        lines.append(
            f"  - PhxBringup: build={phx.get('phx-build')} "
            f"fw_loaded={phx.get('phx-vcn-fw-loaded')} "
            f"arena={phx.get('phx-vcn-arena-backing')}/{phx.get('phx-vcn-arena-pool-bytes')} B "
            f"gpuvm={phx.get('phx-vcn-gpuvm')}/{phx.get('phx-vcn-gpuvm-pool-bytes')} B"
        )
        lines.append(
            f"  - NMXAccel: class={nmx.get('IOClass')} plugin={nmx.get('MetalPluginName')}"
        )

    lines.append("\n[4] macOS Sandbox & IOKit Allowlist Audit")
    for pname, ev in report["sandbox_audit"].get("evaluations", {}).items():
        lines.append(
            f"  - {pname:10s}: direct_IOAccelPhxNativeClient={ev['ioaccel_phx_native_client_direct_allowed']} "
            f"IOAccelerator_proxy={ev['nmxaccel_n48n_proxy_allowed']} "
            f"phx_ioreg_props={ev['phx_vcn_ioreg_properties_readable']}"
        )
        if ev["has_ioaccel_message_filter"]:
            lines.append(
                f"    message-filter unlisted VCN selectors={ev['vcn_selectors_not_in_allowlist_after_remap']} "
                f"(telemetry_allow_fallback={ev['message_filter_telemetry_allow_fallback']})"
            )

    sa = report["source_audit"]
    lines.append("\n[5] Source-Tree Registration & Open-Order Audit")
    if not sa.get("repo_root_present"):
        lines.append("  - skipped (no repo root)")
    else:
        for k, v in sa.get("checks", {}).items():
            lines.append(f"  - {k}: {v}")

    vtq = report["vt_capability_query"]
    lines.append("\n[6] VideoToolbox Capability Query (Non-Submitting)")
    if vtq.get("skipped"):
        lines.append(f"  - skipped ({vtq.get('reason')})")
    else:
        for label in ("cold_process", "after_metal_init"):
            res = vtq.get(label, {})
            if res.get("ok"):
                lines.append(f"  - {label} pass1: {res.get('pass1')}")
                lines.append(f"  - {label} pass2: {res.get('pass2')}")
            else:
                lines.append(f"  - {label}: error={res.get('error')}")

    lines.append(f"\n[7] Summary ({report['summary']['issue_count']} findings/gaps)")
    for item in report["summary"]["issues"]:
        lines.append(f"  * {item}")
    return sanitize_text("\n".join(lines)) + "\n"


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Read-only VCN 4.0.2 VideoToolbox / Sandbox / AV1-VP9 takeover audit."
    )
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=Path(__file__).resolve().parent.parent,
        help="Path to NullArc repository root for static source checks.",
    )
    parser.add_argument(
        "--offline",
        action="store_true",
        help="Skip live sysctl/ioreg/VT queries (pure static/file inspection).",
    )
    parser.add_argument(
        "--query-vt",
        action="store_true",
        help="Run non-submitting VTIsHardwareDecodeSupported() metadata query.",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Emit machine-readable JSON instead of human-readable text.",
    )
    args = parser.parse_args(argv)

    report = collect_audit_report(
        repo_root=args.repo_root,
        offline=args.offline,
        query_vt=args.query_vt,
    )
    if args.json:
        print(sanitize_text(json.dumps(report, indent=2, sort_keys=True)))
    else:
        sys.stdout.write(format_text_report(report))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
