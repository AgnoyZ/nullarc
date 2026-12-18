#!/usr/bin/env python3
"""Read-only macOS ACPI / IOReg / DCN / USB4 topology inspector for NullArc.

Collects non-mutating sleep capability, ACPI wake/PMC/GPIO topology, GPU/DCN
display state, and PCIe/USB4 controller layout on AMD Phoenix/Hawk Point hosts,
strictly scrubbing all PII (serials, SMBIOS UUIDs, MAC addresses, usernames,
private filesystem paths, and hostnames) before emitting JSON or Markdown.

Zero mutations: never modifies EFI, kexts, ACPI, sysctls, pmset settings,
display modes, or GPU state. Standard library only.
"""

from __future__ import annotations

import argparse
import getpass
import json
import os
import plistlib
import re
import socket
import subprocess
import sys
from typing import Any, Callable, Dict, Iterable, List, Optional, Sequence, Tuple

SCHEMA_VERSION = 1

# Exact keys (case-insensitive) that must be dropped or redacted if encountered.
SENSITIVE_KEY_SUBSTRINGS = (
    "serial",
    "uuid",
    "guid",
    "mac-address",
    "macaddress",
    "iomediauuid",
    "mlb",
    "rom",
    "system-id",
    "board-serial",
    "platform-uuid",
    "bootsessionuuid",
    "hostname",
    "username",
    "user-name",
    "owner-name",
)

# Regexes for scrubbing sensitive tokens from arbitrary text values.
RE_UUID = re.compile(
    r"\b[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\b"
)
RE_MAC = re.compile(r"\b(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}\b")
RE_HOME_PATH = re.compile(r"/Users/[^/\s\"'<>:,;)}\]]+")
RE_IPV4 = re.compile(r"\b(?:\d{1,3}\.){3}\d{1,3}\b")
RE_SERIAL_LABEL = re.compile(
    r"(?i)(\b(?:serial(?:\s*number)?|mlb|ioplatformserialnumber|ioplatformuuid)\s*[:=]\s*[\"']?)([A-Za-z0-9_-]{6,})"
)

PCI_CLASS_NAMES = {
    0x030000: "VGA compatible controller",
    0x038000: "Display controller",
    0x040300: "Audio device (HDA)",
    0x048000: "Multimedia controller (ACP)",
    0x060400: "PCI-to-PCI bridge",
    0x0C0330: "USB xHCI controller",
    0x0C0340: "USB4 / Thunderbolt NHI host interface",
    0x108000: "Encryption controller (PSP/CCP)",
    0x118000: "Signal processing controller (NPU/MP2)",
    0x130000: "Non-essential instrumentation",
}

WAKE_TYPE_NAMES = {
    1: "power-button",
    2: "pci-pme-or-lan-wlan",
    4: "rtc-alarm",
}

CommandRunner = Callable[[Sequence[str]], Tuple[int, bytes, bytes]]


def default_runner(argv: Sequence[str], timeout_s: float = 10.0) -> Tuple[int, bytes, bytes]:
    """Execute a read-only probe command without shell interpolation."""
    try:
        proc = subprocess.run(
            list(argv),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=timeout_s,
            check=False,
        )
        return proc.returncode, proc.stdout, proc.stderr
    except (FileNotFoundError, PermissionError, subprocess.TimeoutExpired, OSError) as exc:
        return 127, b"", str(exc).encode("utf-8", errors="replace")


def build_extra_redactions(
    username: Optional[str] = None,
    hostname: Optional[str] = None,
    extra_literals: Optional[Iterable[str]] = None,
) -> List[str]:
    """Build a list of host-local literal strings (username, hostname) to scrub."""
    literals: List[str] = []
    candidates: List[str] = []
    if username is None:
        for getter in (getpass.getuser, lambda: os.environ.get("USER", "")):
            try:
                val = getter()
                if val:
                    candidates.append(val)
            except Exception:
                pass
    elif username:
        candidates.append(username)

    if hostname is None:
        try:
            hn = socket.gethostname()
            if hn:
                candidates.append(hn)
                if "." in hn:
                    candidates.append(hn.split(".", 1)[0])
        except Exception:
            pass
    elif hostname:
        candidates.append(hostname)
        if "." in hostname:
            candidates.append(hostname.split(".", 1)[0])

    if extra_literals:
        candidates.extend(extra_literals)

    seen = set()
    for item in candidates:
        s = str(item).strip()
        # Avoid redacting very short strings (<3 chars) that would corrupt ordinary tokens.
        if len(s) >= 3 and s not in seen:
            seen.add(s)
            literals.append(s)
    # Longest first so partial prefixes do not split longer matches.
    literals.sort(key=len, reverse=True)
    return literals


def scrub_text(text: str, extra_literals: Sequence[str] = ()) -> str:
    """Scrub UUIDs, MACs, /Users/<name> paths, labeled serials, and host literals."""
    if not text:
        return text
    out = RE_HOME_PATH.sub("/Users/<redacted>", text)
    out = RE_UUID.sub("<redacted-uuid>", out)
    out = RE_MAC.sub("<redacted-mac>", out)
    out = RE_SERIAL_LABEL.sub(r"\1<redacted>", out)
    for lit in extra_literals:
        if lit and lit in out:
            out = out.replace(lit, "<redacted>")
    return out


def is_sensitive_key(key: str) -> bool:
    low = key.lower()
    return any(sub in low for sub in SENSITIVE_KEY_SUBSTRINGS)


def sanitize_obj(obj: Any, extra_literals: Sequence[str] = ()) -> Any:
    """Recursively scrub sensitive keys and values from JSON-serializable structures."""
    if isinstance(obj, dict):
        cleaned: Dict[str, Any] = {}
        for k, v in obj.items():
            ks = str(k)
            if is_sensitive_key(ks):
                continue
            cleaned[ks] = sanitize_obj(v, extra_literals)
        return cleaned
    if isinstance(obj, list):
        return [sanitize_obj(x, extra_literals) for x in obj]
    if isinstance(obj, tuple):
        return [sanitize_obj(x, extra_literals) for x in obj]
    if isinstance(obj, bytes):
        return f"<{len(obj)}B>"
    if isinstance(obj, str):
        return scrub_text(obj, extra_literals)
    return obj


def _decode_bytes_ascii(val: Any) -> str:
    if isinstance(val, bytes):
        if len(val) <= 128 and all(32 <= b < 127 or b == 0 for b in val):
            return val.rstrip(b"\x00").decode("ascii", errors="replace")
        return f"<{len(val)}B>"
    if val is None:
        return ""
    return str(val)


def _decode_le_hex(val: Any, nbytes: int) -> Optional[str]:
    if isinstance(val, bytes) and len(val) >= nbytes:
        num = int.from_bytes(val[:nbytes], "little")
        return f"0x{num:0{nbytes * 2}x}"
    if isinstance(val, int):
        return f"0x{val:0{nbytes * 2}x}"
    return None


def parse_fadt_flags(fadt: bytes) -> Dict[str, Any]:
    """Decode key ACPI FADT (FACP) fixed-feature flags (offset 112, 4 bytes LE)."""
    if not isinstance(fadt, (bytes, bytearray)) or len(fadt) < 116:
        return {"available": False, "reason": "fadt-unavailable-or-truncated"}
    flags = int.from_bytes(fadt[112:116], "little")
    return {
        "available": True,
        "revision": int(fadt[8]),
        "length": len(fadt),
        "flags_hex": f"0x{flags:08x}",
        "pwr_button_control_method": bool(flags & (1 << 4)),
        "slp_button_control_method": bool(flags & (1 << 5)),
        "reset_reg_sup": bool(flags & (1 << 10)),
        "s4_rtc_sts_valid": bool(flags & (1 << 16)),
        "remote_power_on_capable": bool(flags & (1 << 17)),
        "hw_reduced_acpi": bool(flags & (1 << 20)),
        "low_power_s0_idle_capable": bool(flags & (1 << 21)),
    }


def parse_pmset_settings(text: str) -> Dict[str, Any]:
    """Parse `pmset -g` output into structured settings and active sleep blockers."""
    settings: Dict[str, Any] = {}
    sleep_preventers: List[str] = []
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.endswith(":"):
            continue
        m = re.match(r"^([A-Za-z0-9_]+)\s+(.+)$", line)
        if not m:
            continue
        key, val_raw = m.group(1), m.group(2).strip()
        if key == "sleep":
            pm = re.match(r"^(\d+)(?:\s+\(sleep prevented by\s+([^)]+)\))?", val_raw)
            if pm:
                settings[key] = int(pm.group(1))
                if pm.group(2):
                    sleep_preventers = [p.strip() for p in pm.group(2).split(",") if p.strip()]
                continue
        if re.fullmatch(r"-?\d+", val_raw):
            settings[key] = int(val_raw)
        else:
            settings[key] = val_raw
    return {
        "settings": settings,
        "sleep_preventers": sleep_preventers,
    }


def parse_pmset_capabilities(text: str) -> List[str]:
    """Parse `pmset -g cap` output into a sorted list of capability tokens."""
    caps: List[str] = []
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.lower().startswith("capabilities for"):
            continue
        if re.fullmatch(r"[A-Za-z0-9_-]+", line):
            caps.append(line)
    return sorted(set(caps))


def parse_pmset_assertions(text: str) -> Dict[str, Any]:
    """Parse `pmset -g assertions` summary flags, kernel assertions, and idle preventers."""
    status: Dict[str, int] = {}
    owners: List[Dict[str, str]] = []
    kernel_assertions: List[str] = []
    idle_preventers: List[str] = []

    section = "none"
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        if line.startswith("Assertion status system-wide:"):
            section = "status"
            continue
        if line.startswith("Listed by owning process:"):
            section = "owners"
            continue
        if line.startswith("Kernel Assertions:"):
            section = "kernel"
            continue
        if line.startswith("Idle sleep preventers:"):
            rest = line.split(":", 1)[1].strip()
            idle_preventers = [x.strip() for x in rest.split(",") if x.strip()]
            section = "none"
            continue

        if section == "status":
            m = re.match(r"^([A-Za-z0-9_]+)\s+(\d+)$", line)
            if m:
                status[m.group(1)] = int(m.group(2))
        elif section == "owners":
            m = re.match(r"^pid\s+\d+\(([^)]+)\):\s+\[[^\]]+\]\s+\S+\s+(\S+)", line)
            if m:
                owners.append({"process": m.group(1), "assertion": m.group(2)})
        elif section == "kernel":
            m = re.search(r"description=(\S+)", line)
            if m:
                kernel_assertions.append(m.group(1))

    return {
        "system_wide": status,
        "process_assertions": owners,
        "kernel_assertions": kernel_assertions,
        "idle_sleep_preventers": idle_preventers,
    }


def parse_sysctl_kv(text: str) -> Dict[str, Any]:
    """Parse `sysctl` output lines (`key: value`) into a sanitized dict."""
    out: Dict[str, Any] = {}
    for raw_line in text.splitlines():
        if ":" not in raw_line:
            continue
        k, v = raw_line.split(":", 1)
        key = k.strip()
        val = v.strip()
        if not key or is_sensitive_key(key):
            continue
        if re.fullmatch(r"-?\d+", val):
            out[key] = int(val)
        else:
            out[key] = val
    return out


def parse_iopm_root_domain(plist_bytes: bytes) -> Dict[str, Any]:
    """Extract sleep/wake capability properties from `ioreg -a -l -r -c IOPMrootDomain -d 1`."""
    if not plist_bytes:
        return {}
    try:
        data = plistlib.loads(plist_bytes)
    except Exception:
        return {}
    nodes = data if isinstance(data, list) else [data]
    for node in nodes:
        if not isinstance(node, dict):
            continue
        if node.get("IOObjectClass") != "IOPMrootDomain" and "IOSleepSupported" not in node:
            continue
        features = node.get("Supported Features", {})
        feature_names = sorted(features.keys()) if isinstance(features, dict) else []
        pm = node.get("IOPowerManagement", {})
        pm_summary = (
            {
                k: pm[k]
                for k in ("CurrentPowerState", "MaxPowerState", "DevicePowerState", "DriverPowerState")
                if k in pm
            }
            if isinstance(pm, dict)
            else {}
        )
        return {
            "io_sleep_supported": bool(node.get("IOSleepSupported", False)),
            "sleep_disabled": bool(node.get("SleepDisabled", False)),
            "clamshell_causes_sleep": bool(node.get("AppleClamshellCausesSleep", False)),
            "hibernate_mode": node.get("Hibernate Mode"),
            "standby_enabled": bool(node.get("Standby Enabled", False)),
            "standby_delay_s": node.get("Standby Delay"),
            "wake_type": node.get("Wake Type"),
            "supported_features": feature_names,
            "power_state": pm_summary,
        }
    return {}


def parse_acpi_platform_expert(plist_bytes: bytes) -> Dict[str, Any]:
    """Extract ACPI statistics and (when exposed) FADT flags from AppleACPIPlatformExpert."""
    result: Dict[str, Any] = {
        "acpi_tables_exposed_unprivileged": False,
        "fadt": {"available": False, "reason": "acpi-tables-not-exposed-by-os"},
        "acpi_statistics": {},
        "dsdt_markers": {},
    }
    if not plist_bytes:
        return result
    try:
        data = plistlib.loads(plist_bytes)
    except Exception:
        return result

    def find_ape(obj: Any) -> Optional[Dict[str, Any]]:
        if isinstance(obj, dict):
            if obj.get("IOObjectClass") == "AppleACPIPlatformExpert" or "ACPI Tables" in obj:
                return obj
            for v in obj.values():
                hit = find_ape(v)
                if hit is not None:
                    return hit
        elif isinstance(obj, list):
            for x in obj:
                hit = find_ape(x)
                if hit is not None:
                    return hit
        return None

    ape = find_ape(data)
    if not ape:
        return result

    stats = ape.get("ACPI Statistics")
    if isinstance(stats, dict):
        result["acpi_statistics"] = {
            k: stats[k]
            for k in ("MethodCount", "SciCount", "GpeCount", "FixedEventCount", "GpeLastDispatched")
            if k in stats
        }

    tables = ape.get("ACPI Tables")
    if isinstance(tables, dict) and tables:
        result["acpi_tables_exposed_unprivileged"] = True
        result["table_names"] = sorted(str(k) for k in tables.keys())
        fadt = tables.get("FACP") or tables.get("FADT")
        if isinstance(fadt, (bytes, bytearray)):
            result["fadt"] = parse_fadt_flags(bytes(fadt))
        dsdt = tables.get("DSDT")
        if isinstance(dsdt, (bytes, bytearray)):
            markers = {}
            for token in (
                b"_S0_",
                b"_S3_",
                b"_S4_",
                b"_S5_",
                b"XS3_",
                b"_PRW",
                b"AMDI0005",
                b"AMDI0006",
                b"AMDI0007",
                b"AMDI0030",
                b"PNP0D80",
                b"ATIF",
                b"AFN7",
            ):
                cnt = dsdt.count(token)
                if cnt:
                    markers[token.decode("ascii")] = cnt
            result["dsdt_markers"] = markers
    return result


def parse_acpi_plane(plist_bytes: bytes) -> Dict[str, Any]:
    """Parse `ioreg -a -l -p IOACPIPlane` for wake GPEs, PMC/GPIO, EC/LID, VGA, and UBTC."""
    summary: Dict[str, Any] = {
        "wake_sources": [],
        "gpio_controller": None,
        "pmc_or_pep_nodes": [],
        "lid_and_buttons": [],
        "typec_ucsi_node": None,
        "vga_acpi_children": [],
    }
    if not plist_bytes:
        return summary
    try:
        data = plistlib.loads(plist_bytes)
    except Exception:
        return summary

    def walk(obj: Any, path: str = "") -> None:
        if isinstance(obj, list):
            for x in obj:
                walk(x, path)
            return
        if not isinstance(obj, dict):
            return
        name = str(obj.get("IORegistryEntryName", ""))
        cur = f"{path}/{name}" if name else path
        hid = _decode_bytes_ascii(obj.get("name"))
        compat = _decode_bytes_ascii(obj.get("compatible"))
        sta = obj.get("_STA")

        if "acpi-wake-gpe" in obj or "acpi-wake-type" in obj:
            wtype = obj.get("acpi-wake-type")
            summary["wake_sources"].append(
                {
                    "path": cur,
                    "hid": hid or None,
                    "gpe": obj.get("acpi-wake-gpe"),
                    "wake_type": wtype,
                    "wake_type_name": WAKE_TYPE_NAMES.get(wtype) if isinstance(wtype, int) else None,
                }
            )

        if hid == "AMDI0030" or compat == "AMDI0030" or name == "GPIO":
            summary["gpio_controller"] = {
                "path": cur,
                "hid": hid or None,
                "compatible": compat or None,
                "sta": sta,
            }

        if any(p in hid or p in compat for p in ("AMDI0005", "AMDI0006", "AMDI0007", "AMDI0052", "PNP0D80")):
            summary["pmc_or_pep_nodes"].append(
                {"path": cur, "hid": hid or None, "compatible": compat or None, "sta": sta}
            )

        if hid in ("PNP0C0D", "PNP0C0C", "PNP0C0E") or name in ("LID0", "PWRB", "SLPB"):
            summary["lid_and_buttons"].append(
                {"path": cur, "name": name, "hid": hid or None, "sta": sta}
            )

        if hid == "USBC000" or compat == "PNP0CA0" or name == "UBTC":
            children = [
                str(ch.get("IORegistryEntryName", ""))
                for ch in obj.get("IORegistryEntryChildren", [])
                if isinstance(ch, dict)
            ]
            summary["typec_ucsi_node"] = {
                "path": cur,
                "hid": hid or None,
                "compatible": compat or None,
                "sta": sta,
                "connectors": children,
            }

        if "/VGA/" in cur or cur.endswith("/VGA"):
            summary["vga_acpi_children"].append(
                {"path": cur, "adr": obj.get("_ADR"), "sta": sta}
            )

        for ch in obj.get("IORegistryEntryChildren", []):
            walk(ch, cur)

    walk(data)
    return summary


def parse_pci_gpu_usb4_branch(plist_bytes: bytes) -> List[Dict[str, Any]]:
    """Parse an `ioreg -a -l -p IOService -n <bridge> -r` dump into sanitized PCI device rows."""
    if not plist_bytes:
        return []
    try:
        data = plistlib.loads(plist_bytes)
    except Exception:
        return []

    devices: List[Dict[str, Any]] = []

    def walk(obj: Any, bridge: str = "") -> None:
        if isinstance(obj, list):
            for x in obj:
                walk(x, bridge)
            return
        if not isinstance(obj, dict):
            return
        cname = str(obj.get("IOObjectClass", ""))
        nname = str(obj.get("IORegistryEntryName", ""))
        next_bridge = bridge
        if cname == "IOPCIDevice":
            vid = _decode_le_hex(obj.get("vendor-id"), 2)
            did = _decode_le_hex(obj.get("device-id"), 2)
            cc_hex = _decode_le_hex(obj.get("class-code"), 3)
            cc_int = int(cc_hex, 16) if cc_hex else None
            drivers = sorted(
                {
                    str(c.get("IOObjectClass", ""))
                    for c in obj.get("IORegistryEntryChildren", [])
                    if isinstance(c, dict) and c.get("IOObjectClass")
                }
            )
            if cc_int == 0x060400 and not bridge:
                next_bridge = nname
            devices.append(
                {
                    "bridge": bridge or nname,
                    "name": nname,
                    "vendor_id": vid,
                    "device_id": did,
                    "class_code": cc_hex,
                    "class_name": PCI_CLASS_NAMES.get(cc_int, "Other PCI device")
                    if cc_int is not None
                    else "Unknown",
                    "acpi_path": obj.get("acpi-path") or None,
                    "attached_drivers": drivers,
                }
            )
        for ch in obj.get("IORegistryEntryChildren", []):
            walk(ch, next_bridge)

    walk(data)
    return devices


def parse_display_nodes(phxfb_plist: bytes, phxbringup_plist: bytes) -> Dict[str, Any]:
    """Extract sanitized PhxBringup and PhxAMDFB display/pipe/cursor/backlight telemetry."""
    gpu: Dict[str, Any] = {}
    framebuffers: List[Dict[str, Any]] = []

    if phxbringup_plist:
        try:
            bdata = plistlib.loads(phxbringup_plist)
            bnodes = bdata if isinstance(bdata, list) else [bdata]
            for n in bnodes:
                if not isinstance(n, dict):
                    continue
                if n.get("IOObjectClass") == "PhxBringup" or "phx-build" in n:
                    gpu = {
                        "phx_build": n.get("phx-build"),
                        "phx_stage": n.get("phx-stage"),
                        "phx_power": n.get("phx-power"),
                        "fb_size_mib": int(n["phx-fb-size"]) >> 20
                        if isinstance(n.get("phx-fb-size"), int)
                        else None,
                        "fb_aperture_mib": int(n["phx-fb-aper-len"]) >> 20
                        if isinstance(n.get("phx-fb-aper-len"), int)
                        else None,
                    }
                    break
        except Exception:
            pass

    if phxfb_plist:
        try:
            fdata = plistlib.loads(phxfb_plist)
            fnodes = fdata if isinstance(fdata, list) else [fdata]
            for n in fnodes:
                if not isinstance(n, dict):
                    continue
                if n.get("IOObjectClass") != "PhxAMDFB" and "PhxFBWidth" not in n:
                    continue
                framebuffers.append(
                    {
                        "name": n.get("IORegistryEntryName", "PhxAMDFB"),
                        "dependent_index": n.get("IOFBDependentIndex"),
                        "built_in": "built-in" in n,
                        "raster_width": n.get("PhxFBWidth"),
                        "raster_height": n.get("PhxFBHeight"),
                        "backing_width": n.get("PhxFBModeBackingWidth"),
                        "backing_height": n.get("PhxFBModeBackingHeight"),
                        "refresh_millihz": n.get("PhxFBRefreshMilliHz"),
                        "htotal": n.get("PhxFBHTotal"),
                        "vtotal": n.get("PhxFBVTotal"),
                        "pixel_clock_hz": n.get("PhxFBEstimatedPixelClock")
                        or n.get("IOFBCurrentPixelClock"),
                        "drr_supported": bool(n.get("PhxFBDrrSupported", 0)),
                        "drr_alt_vtotal": n.get("PhxFBDrrAltVTotal"),
                        "panel_mm": [n.get("PhxFBPanelWidthMm"), n.get("PhxFBPanelHeightMm")]
                        if n.get("PhxFBPanelWidthMm") and n.get("PhxFBPanelHeightMm")
                        else None,
                        "dispclk_khz": n.get("PhxFBHwDispClkKhz"),
                        "dppclk_khz": n.get("PhxFBHwDppClkKhz"),
                        "ten_bit_active": bool(n.get("PhxFB30BitActive", 0)),
                        "ten_bit_eligible": bool(n.get("PhxFB10BitEligible", 0)),
                        "backlight_diag": n.get("PhxFBBacklightDiag"),
                    }
                )
        except Exception:
            pass

    return {
        "phx_bringup": gpu,
        "framebuffer_count": len(framebuffers),
        "framebuffers": framebuffers,
    }


def classify_sleep_and_display(report: Dict[str, Any]) -> Dict[str, Any]:
    """Derive concise engineering readiness flags from the parsed topology report."""
    acpi_expert = report.get("acpi_platform", {})
    fadt = acpi_expert.get("fadt", {})
    acpi_plane = report.get("acpi_plane", {})
    pm_root = report.get("iopm_root_domain", {})
    pmset = report.get("pmset", {}).get("settings", {})
    pci_devices = report.get("pci_topology", [])
    display = report.get("display", {})
    sysctls = report.get("sysctls", {})

    nhi_devs = [d for d in pci_devices if d.get("class_code") == "0x0c0340"]
    nhi_bound = any(bool(d.get("attached_drivers")) for d in nhi_devs)
    gpu_devs = [d for d in pci_devices if d.get("class_code") in ("0x030000", "0x038000")]
    hdau_devs = [d for d in pci_devices if d.get("vendor_id") == "0x1002" and d.get("class_code") == "0x040300"]

    s0ix_fadt: Optional[bool] = fadt.get("low_power_s0_idle_capable") if fadt.get("available") else None
    s3_in_dsdt: Optional[bool] = (
        bool(acpi_expert.get("dsdt_markers", {}).get("_S3_"))
        if acpi_expert.get("acpi_tables_exposed_unprivileged")
        else None
    )

    pmc_hids = [n.get("hid") for n in acpi_plane.get("pmc_or_pep_nodes", []) if n.get("hid")]
    has_amd_pmc = any(h in ("AMDI0005", "AMDI0006", "AMDI0007") for h in pmc_hids)
    has_amd_gpio = acpi_plane.get("gpio_controller") is not None

    blockers: List[str] = []
    if not has_amd_pmc:
        blockers.append("No AMDI0005/0006/0007 PMC ACPI node visible (or masked); verify FADT/DSDT S0ix vs S3 offline")
    if pmset.get("hibernatemode") == 0 and not pm_root.get("standby_enabled"):
        blockers.append("hibernatemode=0 & standby=0 (S4 hibernation disabled in pmset)")
    if sysctls.get("debug.phx_gfxoff") == 0:
        blockers.append("debug.phx_gfxoff=0 (idle GFXOFF opt-in off at boot)")
    if nhi_devs and not nhi_bound:
        blockers.append("USB4/Thunderbolt NHI (0x1022:0x1669) present with no attached macOS NHI/DPIA connection manager")
    if display.get("framebuffer_count", 0) <= 1:
        blockers.append("Single PhxAMDFB head registered (eDP HUBP0/OTG0 only; no multi-head HDMI/USB-C DP instances)")
    if hdau_devs and not any(d.get("attached_drivers") for d in hdau_devs):
        blockers.append("GPU HDMI/DP audio function (0x1002:0x1640) has no attached driver")

    return {
        "os_sleep_supported": bool(pm_root.get("io_sleep_supported")),
        "hibernatemode": pmset.get("hibernatemode"),
        "fadt_low_power_s0_idle": s0ix_fadt,
        "dsdt_s3_present": s3_in_dsdt,
        "amd_pmc_acpi_present": has_amd_pmc,
        "amd_gpio_acpi_present": has_amd_gpio,
        "gpu_count": len(gpu_devs),
        "usb4_nhi_count": len(nhi_devs),
        "usb4_nhi_driver_attached": nhi_bound,
        "framebuffer_count": display.get("framebuffer_count", 0),
        "blockers": blockers,
    }


def collect_host_report(
    runner: CommandRunner = default_runner,
    extra_literals: Optional[Sequence[str]] = None,
) -> Dict[str, Any]:
    """Run all read-only macOS probes and assemble a PII-sanitized report dict."""
    redactions = list(extra_literals) if extra_literals is not None else build_extra_redactions()

    def run_text(argv: Sequence[str]) -> str:
        rc, out, _ = runner(argv)
        if rc != 0:
            return ""
        return out.decode("utf-8", errors="replace")

    def run_bytes(argv: Sequence[str]) -> bytes:
        rc, out, _ = runner(argv)
        if rc != 0:
            return b""
        return out

    pmset_g = parse_pmset_settings(run_text(["pmset", "-g"]))
    pmset_cap = parse_pmset_capabilities(run_text(["pmset", "-g", "cap"]))
    pmset_assert = parse_pmset_assertions(run_text(["pmset", "-g", "assertions"]))

    sysctl_keys = [
        "machdep.cpu.brand_string",
        "kern.osproductversion",
        "kern.osversion",
        "hw.ncpu",
        "hw.memsize",
        "kern.hibernatemode",
        "kern.hibernatecount",
        "debug.phx_pm_state",
        "debug.phx_pm_mode",
        "debug.phx_pm_cg",
        "debug.phx_pm_dpm_min",
        "debug.phx_pm_dpm_max",
        "debug.phx_gfxoff",
        "debug.phx_gfxoff_state",
        "debug.phx_gfxoff_sdma_ok",
        "debug.phx_s4_saves",
        "debug.phx_s4_restores",
        "debug.phx_pm_gate_suspended",
        "debug.phx_pm_willsleep",
        "debug.phx_pm_didwake",
        "debug.phx_pm_didwake_duplicate",
        "debug.phx_vcn_power_ref",
        "debug.phxfb_zerocopy",
        "debug.phxfb_hwcursor",
        "debug.phxagdc",
        "debug.phx_smc_enabled",
        "debug.phx_smc_root_bound",
    ]
    sysctls = parse_sysctl_kv(run_text(["sysctl", "-i"] + sysctl_keys))

    iopm_root = parse_iopm_root_domain(
        run_bytes(["ioreg", "-a", "-l", "-r", "-c", "IOPMrootDomain", "-d", "1"])
    )
    acpi_platform = parse_acpi_platform_expert(
        run_bytes(["ioreg", "-a", "-l", "-r", "-n", "AppleACPIPlatformExpert", "-d", "1"])
    )
    acpi_plane = parse_acpi_plane(run_bytes(["ioreg", "-a", "-l", "-p", "IOACPIPlane"]))

    pci_devices: List[Dict[str, Any]] = []
    for bridge in ("GP17", "GP18", "GP19", "GP12"):
        pci_devices.extend(
            parse_pci_gpu_usb4_branch(
                run_bytes(["ioreg", "-a", "-l", "-p", "IOService", "-n", bridge, "-r"])
            )
        )

    display = parse_display_nodes(
        run_bytes(["ioreg", "-a", "-l", "-r", "-c", "PhxAMDFB", "-d", "1"]),
        run_bytes(["ioreg", "-a", "-l", "-r", "-c", "PhxBringup", "-d", "1"]),
    )

    report: Dict[str, Any] = {
        "schema_version": SCHEMA_VERSION,
        "read_only": True,
        "sanitized": True,
        "host": {
            "cpu_brand": sysctls.get("machdep.cpu.brand_string"),
            "os_product_version": sysctls.get("kern.osproductversion"),
            "os_build": sysctls.get("kern.osversion"),
            "logical_cpus": sysctls.get("hw.ncpu"),
            "memory_gib": (int(sysctls["hw.memsize"]) >> 30)
            if isinstance(sysctls.get("hw.memsize"), int)
            else None,
        },
        "pmset": {
            "settings": pmset_g["settings"],
            "sleep_preventers": pmset_g["sleep_preventers"],
            "capabilities": pmset_cap,
            "assertions": pmset_assert,
        },
        "iopm_root_domain": iopm_root,
        "acpi_platform": acpi_platform,
        "acpi_plane": acpi_plane,
        "pci_topology": pci_devices,
        "display": display,
        "sysctls": sysctls,
    }
    report["assessment"] = classify_sleep_and_display(report)
    return sanitize_obj(report, redactions)


def render_markdown(report: Dict[str, Any]) -> str:
    """Render a sanitized topology report as concise Markdown."""
    host = report.get("host", {})
    pmset = report.get("pmset", {})
    settings = pmset.get("settings", {})
    iopm = report.get("iopm_root_domain", {})
    acpi = report.get("acpi_platform", {})
    fadt = acpi.get("fadt", {})
    plane = report.get("acpi_plane", {})
    display = report.get("display", {})
    assess = report.get("assessment", {})

    lines: List[str] = [
        "# NullArc Sleep & External Display Topology Audit (Sanitized)",
        "",
        "## Host Summary",
        f"- **CPU**: `{host.get('cpu_brand') or 'unknown'}` ({host.get('logical_cpus') or '?'} logical CPUs, {host.get('memory_gib') or '?'} GiB RAM)",
        f"- **macOS**: `{host.get('os_product_version') or '?'}` (`{host.get('os_build') or '?'}`)",
        "",
        "## Sleep / Power Capabilities",
        f"- **IOSleepSupported**: `{iopm.get('io_sleep_supported')}` | **SleepDisabled**: `{iopm.get('sleep_disabled')}` | **ClamshellCausesSleep**: `{iopm.get('clamshell_causes_sleep')}`",
        f"- **pmset**: `hibernatemode={settings.get('hibernatemode')}`, `standby={settings.get('standby')}`, `sleep={settings.get('sleep')}`, `displaysleep={settings.get('displaysleep')}`",
        f"- **FADT LowPowerS0IdleCapable**: `{fadt.get('low_power_s0_idle_capable') if fadt.get('available') else 'unavailable (' + str(fadt.get('reason', 'not-exposed')) + ')'}`",
        f"- **AMD GPIO (`AMDI0030`)**: `{bool(plane.get('gpio_controller'))}` | **AMD PMC (`AMDI0005/06/07`)**: `{assess.get('amd_pmc_acpi_present')}`",
        f"- **ACPI Wake Sources (`_PRW` / `acpi-wake-*`)**: `{len(plane.get('wake_sources', []))}` node(s)",
    ]

    if pmset.get("sleep_preventers"):
        lines.append(f"- **Active Sleep Preventers**: `{', '.join(pmset['sleep_preventers'])}`")

    lines.extend(["", "## GPU, Display & USB4 PCIe Topology", ""])
    lines.append("| Bridge | Node | PCI ID | Class | Attached Drivers |")
    lines.append("|---|---|---|---|---|")
    for dev in report.get("pci_topology", []):
        pci_id = f"{dev.get('vendor_id') or '?'}:{dev.get('device_id') or '?'}"
        drivers = ", ".join(dev.get("attached_drivers") or []) or "*(none)*"
        lines.append(
            f"| `{dev.get('bridge')}` | `{dev.get('name')}` | `{pci_id}` | {dev.get('class_name')} (`{dev.get('class_code') or '?'}`) | {drivers} |"
        )

    lines.extend(["", "## Display Heads (`PhxAMDFB`)", ""])
    fbs = display.get("framebuffers", [])
    if not fbs:
        lines.append("- *(no PhxAMDFB instances detected)*")
    else:
        for fb in fbs:
            lines.append(
                f"- **{fb.get('name')}** (idx `{fb.get('dependent_index')}`, built-in=`{fb.get('built_in')}`): "
                f"`{fb.get('raster_width')}x{fb.get('raster_height')}` @ `{fb.get('refresh_millihz')} mHz` "
                f"(pclk `{fb.get('pixel_clock_hz')} Hz`, DRR=`{fb.get('drr_supported')}`, 10-bit=`{fb.get('ten_bit_active')}`)"
            )

    typec = plane.get("typec_ucsi_node")
    if typec:
        lines.extend(
            [
                "",
                "## USB-C / UCSI ACPI Node",
                f"- `{typec.get('path')}` (`{typec.get('hid')}` / `{typec.get('compatible')}`), connectors: `{typec.get('connectors')}`",
            ]
        )

    lines.extend(["", "## Engineering Blockers Identified", ""])
    for blocker in assess.get("blockers", []):
        lines.append(f"- {blocker}")
    lines.append("")
    return "\n".join(lines)


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Read-only, PII-sanitized macOS sleep & external display topology inspector."
    )
    parser.add_argument(
        "--format",
        choices=("json", "markdown"),
        default="json",
        help="Output format (default: json).",
    )
    parser.add_argument(
        "--output",
        type=str,
        default=None,
        help="Optional file path to write output instead of stdout.",
    )
    args = parser.parse_args(argv)

    report = collect_host_report()
    if args.format == "markdown":
        rendered = render_markdown(report)
    else:
        rendered = json.dumps(report, indent=2, sort_keys=True) + "\n"

    if args.output:
        with open(args.output, "w", encoding="utf-8") as fh:
            fh.write(rendered)
    else:
        sys.stdout.write(rendered)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
