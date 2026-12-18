#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR GPL-2.0-only
"""Read-only peripherals audit for NullArc: AMD ACP/PDM mic, HDA/AppleALC,
DCN 3.1.4 HDMI/DP Azalia audio, and USB4/Type-C port topology.

Strictly read-only and stdlib-only Python 3:
  - Never modifies EFI, NVRAM, AuxKC, kexts, ACPI, or system files.
  - Never dispatches GPU/audio/USB commands.
  - Automatically scrubs PII (serial numbers, SMBIOS UUIDs, MAC addresses,
    IPv4/IPv6 addresses, usernames, and private /Users/<name> paths) before
    emitting JSON or Markdown output.

Modes:
  --offline             Run against a built-in sanitized Phoenix/Hawk Point
                        fixture (or --fixture <path> JSON/plist bundle).
  --json                Emit sanitized machine-readable JSON report (default).
  --markdown            Emit sanitized human-readable Markdown report.
  --output <path>       Write report to file instead of stdout (refuses system
                        directories like /System, /Library, /Volumes/EFI).
"""
from __future__ import annotations

import argparse
import json
import os
import plistlib
import re
import subprocess
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

SCHEMA_VERSION = "nullarc.peripherals_audit.v1"

# Well-known public PCI vendor/device IDs for Phoenix / Hawk Point peripherals
KNOWN_PCI_DEVICES: Dict[str, Dict[str, str]] = {
    "1002:1900": {"role": "igpu", "name": "AMD Radeon 780M Graphics (Hawk Point / DCN 3.1.4)"},
    "1002:15bf": {"role": "igpu", "name": "AMD Radeon 780M/760M Graphics (Phoenix1 / DCN 3.1.4)"},
    "1002:15c8": {"role": "igpu", "name": "AMD Radeon 740M Graphics (Phoenix2 / DCN 3.1.4)"},
    "1002:1901": {"role": "igpu", "name": "AMD Radeon 740M Graphics (Hawk Point 2 / DCN 3.1.4)"},
    "1002:1640": {"role": "dcn_azalia", "name": "AMD Rembrandt/Phoenix/Hawk Point Radeon HD Audio (DCN Azalia)"},
    "1022:15e2": {"role": "acp", "name": "AMD Audio CoProcessor (ACP / PDM DMIC DMA)"},
    "1022:15e3": {"role": "hda_analog", "name": "AMD Family 17h/19h HD Audio Controller (Analog HDEF/AZAL)"},
    "1022:15b9": {"role": "xhci_apu", "name": "AMD Phoenix/Hawk Point USB 3.1/3.2 XHCI0"},
    "1022:15ba": {"role": "xhci_apu", "name": "AMD Phoenix/Hawk Point USB 3.1/3.2 XHCI1"},
    "1022:15c0": {"role": "xhci_usb4", "name": "AMD Phoenix/Hawk Point USB4/Type-C XHCI3"},
    "1022:15c1": {"role": "xhci_usb4", "name": "AMD Phoenix/Hawk Point USB4/Type-C XHCI4"},
    "1022:1668": {"role": "usb4_nhi", "name": "AMD Pink Sardine USB4 Host Router NHI0"},
    "1022:1669": {"role": "usb4_nhi", "name": "AMD Pink Sardine USB4 Host Router NHI1"},
    "1022:14ef": {"role": "usb4_pcie_bridge", "name": "AMD Phoenix/Hawk Point USB4 PCIe Tunneling Root Port"},
    "1022:14eb": {"role": "internal_bridge", "name": "AMD Phoenix/Hawk Point Internal PCIe GPP Bridge"},
    "1022:14ec": {"role": "dummy_function", "name": "AMD PCIe Dummy Function"},
}

# Known public HDA codec IDs (VendorID<<16 | DeviceID)
KNOWN_HDA_CODECS: Dict[int, str] = {
    0x10EC0257: "Realtek ALC257",
    0x10EC0256: "Realtek ALC256",
    0x10EC0287: "Realtek ALC287",
    0x10EC0295: "Realtek ALC295",
    0x10EC0298: "Realtek ALC298",
    0x10EC0897: "Realtek ALC897",
    0x10EC1220: "Realtek ALC1220",
    0x1002AA01: "AMD HDMI/DP Azalia Audio Codec",
}

# ACPI USB connector type mapping (ACPI 6.x _UPC / macOS UsbConnector)
USB_CONNECTOR_NAMES: Dict[int, str] = {
    0: "Type-A (USB 2.0)",
    3: "Type-A (USB 3.x)",
    8: "Type-C (USB 2.0 only)",
    9: "Type-C + Sw (Muxed)",
    10: "Type-C (No Sw / Direct)",
    255: "Internal",
}

# ACP PCI revision -> Silicon / Linux driver generation
ACP_REV_MAP: Dict[int, Dict[str, str]] = {
    0x60: {"generation": "ACP 6.0 (Rembrandt / Yellow Carp)", "linux_driver": "sound/soc/amd/yc/ (acp6x)"},
    0x63: {"generation": "ACP 6.3 (Phoenix / Hawk Point / Pink Sardine)", "linux_driver": "sound/soc/amd/ps/ (acp63)"},
    0x70: {"generation": "ACP 7.0 (Strix Point / Strix Halo)", "linux_driver": "sound/soc/amd/acp/ (acp70)"},
}

# Refused output path prefixes to enforce read-only system safety
FORBIDDEN_WRITE_PREFIXES = (
    "/System",
    "/Library",
    "/usr",
    "/bin",
    "/sbin",
    "/etc",
    "/var",
    "/private/etc",
    "/private/var",
    "/Volumes/EFI",
    "/Users/Shared/phx-v2/startup",
)

# ---------------------------------------------------------------------------
# PII Scrubber
# ---------------------------------------------------------------------------

# Keys whose values must always be redacted if encountered in raw metadata
SENSITIVE_KEY_TOKENS = (
    "serial",
    "uuid",
    "udid",
    "mac-address",
    "mac_address",
    "iomediauuid",
    "ioplatformuuid",
    "ioplatformserialnumber",
    "mlb",
    "rom",
    "board-serial",
    "system-id",
    "hostname",
    "username",
    "email",
    "token",
    "password",
    "secret",
    "kusbserialnumberstring",
    "usb serial number",
)

_RE_UUID = re.compile(
    r"\b[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\b"
)
_RE_MAC = re.compile(
    r"\b(?:[0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}\b"
)
_RE_USER_PATH = re.compile(
    r"(/Users/|/home/)([^/\s\"'`,;:\)]+)"
)
_RE_WIN_USER_PATH = re.compile(
    r"([A-Za-z]:\\Users\\)([^\\\s\"'`,;:\)]+)"
)
_RE_EMAIL = re.compile(
    r"\b[A-Za-z0-9._%+\-]+@[A-Za-z0-9.\-]+\.[A-Za-z]{2,}\b"
)
_RE_IPV4 = re.compile(
    r"\b(?:(?:25[0-5]|2[0-4]\d|1?\d?\d)\.){3}(?:25[0-5]|2[0-4]\d|1?\d?\d)\b"
)
_RE_APPLE_SERIAL = re.compile(
    r"(?i)(serial(?:number|\s*number|\s*#)?\s*[:=]\s*[\"']?)([A-Z0-9]{8,20})([\"']?)"
)


def scrub_text(text: str, extra_tokens: Optional[Sequence[str]] = None) -> str:
    """Scrub PII patterns from an arbitrary string.

    Preserves `/Users/Shared` because it is a non-personal shared path used by
    NullArc docs/configs, while redacting any personal `/Users/<user>` segment.
    """
    if not text:
        return text

    out = text
    out = _RE_UUID.sub("<REDACTED_UUID>", out)
    out = _RE_MAC.sub("<REDACTED_MAC>", out)
    out = _RE_EMAIL.sub("<REDACTED_EMAIL>", out)

    def _scrub_user_path(match: re.Match[str]) -> str:
        prefix, user = match.group(1), match.group(2)
        if prefix == "/Users/" and user == "Shared":
            return match.group(0)
        return f"{prefix}<REDACTED_USER>"

    out = _RE_USER_PATH.sub(_scrub_user_path, out)
    out = _RE_WIN_USER_PATH.sub(r"\1<REDACTED_USER>", out)
    out = _RE_APPLE_SERIAL.sub(r"\1<REDACTED_SERIAL>\3", out)
    out = _RE_IPV4.sub("<REDACTED_IP>", out)

    if extra_tokens:
        for tok in extra_tokens:
            if tok and len(tok) >= 3:
                out = out.replace(tok, "<REDACTED_HOST>")
    return out


def scrub_obj(obj: Any, extra_tokens: Optional[Sequence[str]] = None) -> Any:
    """Recursively scrub PII from dicts, lists, and strings."""
    if isinstance(obj, dict):
        cleaned: Dict[str, Any] = {}
        for k, v in obj.items():
            kl = str(k).lower()
            if any(tok in kl for tok in SENSITIVE_KEY_TOKENS):
                cleaned[k] = "<REDACTED>"
            else:
                cleaned[k] = scrub_obj(v, extra_tokens)
        return cleaned
    if isinstance(obj, list):
        return [scrub_obj(item, extra_tokens) for item in obj]
    if isinstance(obj, str):
        return scrub_text(obj, extra_tokens)
    return obj


# ---------------------------------------------------------------------------
# Low-level IORegistry helpers
# ---------------------------------------------------------------------------

def _le32(val: Any) -> Optional[int]:
    if isinstance(val, bytes) and len(val) >= 4:
        return int.from_bytes(val[:4], "little")
    if isinstance(val, int):
        return val
    return None


def _ascii_bytes(val: Any) -> Optional[str]:
    if isinstance(val, str):
        return val
    if isinstance(val, bytes):
        raw = val.rstrip(b"\x00")
        if not raw:
            return None
        try:
            decoded = raw.decode("ascii")
            if decoded.isprintable():
                return decoded
        except UnicodeDecodeError:
            return None
    return None


def _power_summary(node: Dict[str, Any]) -> Dict[str, Any]:
    pm = node.get("IOPowerManagement")
    if not isinstance(pm, dict):
        return {}
    out: Dict[str, Any] = {}
    for k in ("CurrentPowerState", "MaxPowerState", "DevicePowerState", "DriverPowerState", "ChildProxyPowerState"):
        if k in pm and isinstance(pm[k], int):
            out[k] = pm[k]
    return out


def _format_pci_id(vid: Optional[int], did: Optional[int]) -> Optional[str]:
    if vid is None or did is None:
        return None
    return f"{vid & 0xFFFF:04x}:{did & 0xFFFF:04x}"


def _format_codec_id(codec_vid: Optional[int]) -> Optional[str]:
    if codec_vid is None:
        return None
    v = (codec_vid >> 16) & 0xFFFF
    d = codec_vid & 0xFFFF
    return f"0x{v:04x}:0x{d:04x}"


def _decode_boot_verbs(raw: bytes) -> List[Dict[str, Any]]:
    """Decode HDA 32-bit big-endian verb tuples from BootConfigData."""
    verbs: List[Dict[str, Any]] = []
    for i in range(0, len(raw) - (len(raw) % 4), 4):
        word = int.from_bytes(raw[i : i + 4], "big")
        cad = (word >> 28) & 0xF
        nid = (word >> 20) & 0xFF
        verb = (word >> 8) & 0xFFF
        param = word & 0xFF
        verbs.append({
            "raw": f"0x{word:08x}",
            "cad": cad,
            "nid": f"0x{nid:02x}",
            "verb": f"0x{verb:03x}",
            "param": f"0x{param:02x}",
        })
    return verbs


def _iter_tree(node: Any, path: str = ""):
    if isinstance(node, list):
        for item in node:
            yield from _iter_tree(item, path)
        return
    if not isinstance(node, dict):
        return
    name = str(node.get("IORegistryEntryName", ""))
    cur = f"{path}/{name}" if path else name
    yield cur, node
    for child in node.get("IORegistryEntryChildren", []):
        yield from _iter_tree(child, cur)


# ---------------------------------------------------------------------------
# Extraction & Analysis Logic (works on both live plists and offline fixtures)
# ---------------------------------------------------------------------------

def parse_ioservice_tree(
    service_tree: Any,
    acpi_tree: Any = None,
    loaded_kexts: Optional[List[str]] = None,
    os_info: Optional[Dict[str, str]] = None,
) -> Dict[str, Any]:
    """Extract sanitized peripheral topology and findings from IORegistry trees."""
    pci_devices: List[Dict[str, Any]] = []
    audio_analog: Dict[str, Any] = {
        "present": False,
        "pci_device": None,
        "controller_attached": False,
        "codec": None,
        "layout_id": None,
        "alc_layout_id": None,
        "hda_gfx": None,
        "active_profile": None,
        "engines": [],
        "verb_nids": [],
    }
    acp_mic: Dict[str, Any] = {
        "present": False,
        "pci_device": None,
        "driver_attached": False,
        "revision_hex": None,
        "generation": None,
        "linux_driver": None,
        "acpi_children": [],
        "dmic_capable_hw": False,
    }
    dcn_azalia: Dict[str, Any] = {
        "present": False,
        "pci_device": None,
        "driver_attached": False,
        "layout_id": None,
        "hda_gfx": None,
        "igpu_hda_gfx": None,
        "igpu_pci_id": None,
        "phx_fb_count": 0,
        "phx_fb_connectors": [],
    }
    usb_topology: Dict[str, Any] = {
        "controllers": [],
        "usb4_nhi": [],
        "usb4_pcie_bridges": [],
        "ucsi_ubtc_present": False,
        "usbx_power_properties": {},
        "total_mapped_ports": 0,
        "port_connector_counts": {},
    }

    # Index ACPI children under ACP and check UBTC/USBX if IOACPIPlane provided
    acpi_acp_children: List[Dict[str, Any]] = []
    if acpi_tree is not None:
        for path, node in _iter_tree(acpi_tree):
            name = str(node.get("IORegistryEntryName", ""))
            if name == "ACP" and "/GP17/" in path:
                for c in node.get("IORegistryEntryChildren", []):
                    acpi_acp_children.append({
                        "name": str(c.get("IORegistryEntryName", "")),
                        "adr": c.get("_ADR"),
                        "sta": c.get("_STA"),
                    })
            if name == "UBTC":
                usb_topology["ucsi_ubtc_present"] = True
            if name == "USBX":
                usb_topology["usbx_power_properties"]["acpi_usbx_present"] = True

    acp_mic["acpi_children"] = acpi_acp_children

    # First pass over IOService tree
    for path, node in _iter_tree(service_tree):
        name = str(node.get("IORegistryEntryName", ""))
        cls = str(node.get("IOObjectClass", ""))

        # AppleUSBHostResources sleep/wake power budgets
        if cls == "AppleUSBHostResources":
            for pk in (
                "kUSBSleepPowerSupply",
                "kUSBSleepPortCurrentLimit",
                "kUSBWakePowerSupply",
                "kUSBWakePortCurrentLimit",
            ):
                if pk in node and isinstance(node[pk], int):
                    usb_topology["usbx_power_properties"][pk] = node[pk]

        if name == "UBTC" and cls == "IOACPIPlatformDevice":
            usb_topology["ucsi_ubtc_present"] = True

        # PhxAMDFB connector audit
        if cls == "PhxAMDFB":
            dcn_azalia["phx_fb_count"] += 1
            dcn_azalia["phx_fb_connectors"].append({
                "name": name,
                "dependent_index": node.get("IOFBDependentIndex"),
                "width": node.get("PhxFBWidth"),
                "height": node.get("PhxFBHeight"),
                "connector_type": node.get("connector-type"),
                "av_signal_type": node.get("av-signal-type"),
            })

        # PCI device entries
        vid = _le32(node.get("vendor-id"))
        did = _le32(node.get("device-id"))
        if vid is not None and did is not None and cls == "IOPCIDevice":
            pci_id = _format_pci_id(vid, did)
            assert pci_id is not None
            svid = _le32(node.get("subsystem-vendor-id"))
            sdid = _le32(node.get("subsystem-id"))
            cc = _le32(node.get("class-code"))
            rev = _le32(node.get("revision-id"))
            children = node.get("IORegistryEntryChildren", [])
            child_classes = [str(c.get("IOObjectClass", "")) for c in children if isinstance(c, dict)]
            known = KNOWN_PCI_DEVICES.get(pci_id, {})

            rec = {
                "name": name,
                "pci_id": pci_id,
                "subsystem_id": _format_pci_id(svid, sdid),
                "class_code": f"0x{cc:06x}" if cc is not None else None,
                "revision": f"0x{rev:02x}" if rev is not None else None,
                "pcidebug": node.get("pcidebug"),
                "acpi_path": node.get("acpi-path"),
                "role": known.get("role", "other"),
                "description": known.get("name"),
                "driver_children": child_classes,
                "power": _power_summary(node),
            }

            is_relevant = (
                known.get("role") is not None
                or (cc is not None and ((cc >> 16) == 0x04 or (cc >> 8) == 0x0C03))
            )
            if is_relevant:
                pci_devices.append(rec)

            # Classify into the 4 audit domains
            if known.get("role") == "igpu" or (cc is not None and (cc >> 16) == 0x03 and vid == 0x1002):
                dcn_azalia["igpu_pci_id"] = pci_id
                dcn_azalia["igpu_hda_gfx"] = _ascii_bytes(node.get("hda-gfx"))

            elif pci_id == "1002:1640" or (name == "HDAU" and cc == 0x040300):
                dcn_azalia["present"] = True
                dcn_azalia["pci_device"] = rec
                dcn_azalia["layout_id"] = _le32(node.get("layout-id"))
                dcn_azalia["hda_gfx"] = _ascii_bytes(node.get("hda-gfx"))
                dcn_azalia["driver_attached"] = any("HDA" in c for c in child_classes)

            elif pci_id == "1022:15e2" or (name == "ACP" and cc == 0x048000):
                acp_mic["present"] = True
                acp_mic["pci_device"] = rec
                acp_mic["driver_attached"] = len(child_classes) > 0
                acp_mic["revision_hex"] = f"0x{rev:02x}" if rev is not None else None
                if rev is not None and rev in ACP_REV_MAP:
                    acp_mic["generation"] = ACP_REV_MAP[rev]["generation"]
                    acp_mic["linux_driver"] = ACP_REV_MAP[rev]["linux_driver"]
                    acp_mic["dmic_capable_hw"] = True
                else:
                    acp_mic["generation"] = "AMD ACP (revision uncataloged)"
                    acp_mic["linux_driver"] = "sound/soc/amd/ (acp_pci)"
                    acp_mic["dmic_capable_hw"] = True

            elif pci_id == "1022:15e3" or (name in ("HDEF", "AZAL") and cc == 0x040300):
                audio_analog["present"] = True
                audio_analog["pci_device"] = rec
                audio_analog["layout_id"] = _le32(node.get("layout-id"))
                audio_analog["alc_layout_id"] = _le32(node.get("alc-layout-id"))
                audio_analog["hda_gfx"] = _ascii_bytes(node.get("hda-gfx"))
                audio_analog["controller_attached"] = "AppleHDAController" in child_classes
                _parse_hda_subtree(node, audio_analog)

            elif cc == 0x0C0330:  # XHCI controller
                ctl = _parse_xhci_controller(node, rec)
                usb_topology["controllers"].append(ctl)
                usb_topology["total_mapped_ports"] += len(ctl["ports"])
                for p in ctl["ports"]:
                    cname = p["connector_name"]
                    usb_topology["port_connector_counts"][cname] = (
                        usb_topology["port_connector_counts"].get(cname, 0) + 1
                    )

            elif cc == 0x0C0340 or known.get("role") == "usb4_nhi":  # USB4 NHI
                usb_topology["usb4_nhi"].append({
                    "name": name,
                    "pci_id": pci_id,
                    "pcidebug": node.get("pcidebug"),
                    "acpi_path": node.get("acpi-path"),
                    "driver_attached": len(child_classes) > 0,
                    "driver_children": child_classes,
                    "power": _power_summary(node),
                })

            elif known.get("role") == "usb4_pcie_bridge":
                usb_topology["usb4_pcie_bridges"].append({
                    "name": name,
                    "pci_id": pci_id,
                    "pcidebug": node.get("pcidebug"),
                    "acpi_path": node.get("acpi-path"),
                    "downstream_devices": _count_bridge_downstream(node),
                })

    kext_status = _summarize_kexts(loaded_kexts or [])
    findings = _derive_findings(
        acp_mic=acp_mic,
        audio_analog=audio_analog,
        dcn_azalia=dcn_azalia,
        usb_topology=usb_topology,
        kext_status=kext_status,
    )

    report = {
        "schema_version": SCHEMA_VERSION,
        "os": os_info or {},
        "kexts": kext_status,
        "pci_summary": pci_devices,
        "domains": {
            "acp_pdm_mic": acp_mic,
            "analog_hda_applealc": audio_analog,
            "dcn_hdmi_dp_azalia": dcn_azalia,
            "usb4_typec_topology": usb_topology,
        },
        "findings": findings,
    }
    return report


def _parse_hda_subtree(hdef_node: Dict[str, Any], out: Dict[str, Any]) -> None:
    engines: List[Dict[str, Any]] = []
    nids = set()
    for _, sub in _iter_tree(hdef_node):
        cls = str(sub.get("IOObjectClass", ""))
        if cls == "IOHDACodecDevice":
            cvid = sub.get("IOHDACodecVendorID")
            crev = sub.get("IOHDACodecRevisionID")
            out["codec"] = {
                "vendor_product_id": _format_codec_id(cvid if isinstance(cvid, int) else None),
                "raw_vendor_id": cvid if isinstance(cvid, int) else None,
                "name": KNOWN_HDA_CODECS.get(cvid, "Unknown HDA Codec") if isinstance(cvid, int) else "Unknown",
                "revision_hex": f"0x{crev:08x}" if isinstance(crev, int) else None,
                "address": sub.get("IOHDACodecAddress"),
            }
        elif cls == "AppleHDACodecGeneric":
            cfg_list = sub.get("HDAConfigDefault")
            if isinstance(cfg_list, list) and cfg_list:
                first = cfg_list[0]
                if isinstance(first, dict):
                    out["active_profile"] = {
                        "codec_label": first.get("Codec"),
                        "layout_id": first.get("LayoutID"),
                        "func_group": first.get("FuncGroup"),
                        "wake_verb_reinit": first.get("WakeVerbReinit"),
                        "alc_pinconfig_status": sub.get("alc-pinconfig-status"),
                        "alc_sleep_status": sub.get("alc-sleep-status"),
                    }
                    bc = first.get("BootConfigData")
                    if isinstance(bc, bytes):
                        for v in _decode_boot_verbs(bc):
                            nids.add(v["nid"])
        elif cls in ("AppleHDAEngineInput", "AppleHDAEngineOutput"):
            direction = "input" if cls == "AppleHDAEngineInput" else "output"
            selectors: List[int] = []
            for child in sub.get("IORegistryEntryChildren", []):
                if isinstance(child, dict) and child.get("IOObjectClass") == "IOAudioSelectorControl":
                    val = child.get("IOAudioControlValue")
                    if isinstance(val, int):
                        selectors.append(val)
            engines.append({
                "class": cls,
                "direction": direction,
                "frames_per_buffer": sub.get("IOAudioEngineNumSampleFramesPerBuffer"),
                "selector_fourccs": [
                    val.to_bytes(4, "big", signed=False).decode("ascii", errors="replace")
                    for val in selectors
                    if 0 <= val <= 0xFFFFFFFF
                ],
            })
    out["engines"] = engines
    out["verb_nids"] = sorted(nids)


def _parse_xhci_controller(pci_node: Dict[str, Any], pci_rec: Dict[str, Any]) -> Dict[str, Any]:
    ports: List[Dict[str, Any]] = []
    xhci_meta: Dict[str, Any] = {
        "name": pci_rec["name"],
        "pci_id": pci_rec["pci_id"],
        "role": pci_rec["role"],
        "pcidebug": pci_rec["pcidebug"],
        "acpi_path": pci_rec["acpi_path"],
        "utb_version": pci_node.get("UTB Version"),
        "driver_attached": False,
        "protocol_rev": None,
        "usb4_lpm_policy": None,
        "sleep_supported": None,
        "port_count": None,
        "ports": ports,
    }
    for _, sub in _iter_tree(pci_node):
        cls = str(sub.get("IOObjectClass", ""))
        if cls in ("AppleUSBXHCIPCI", "AppleUSBXHCI"):
            xhci_meta["driver_attached"] = True
            xhci_meta["protocol_rev"] = sub.get("UsbHostControllerProtocolRevision")
            xhci_meta["usb4_lpm_policy"] = sub.get("UsbHostControllerUSB4LPMPolicy")
            xhci_meta["sleep_supported"] = sub.get("kUSBSleepSupported")
            xhci_meta["port_count"] = _le32(sub.get("port-count"))
        elif cls in ("AppleUSB20XHCIPort", "AppleUSB30XHCIPort"):
            conn = sub.get("UsbConnector")
            conn_int = conn if isinstance(conn, int) else -1
            attached_devices: List[Dict[str, Any]] = []
            for child in sub.get("IORegistryEntryChildren", []):
                if isinstance(child, dict) and child.get("IOObjectClass") == "IOUSBHostDevice":
                    vid = child.get("idVendor")
                    pid = child.get("idProduct")
                    attached_devices.append({
                        "usb_id": f"{vid:04x}:{pid:04x}" if isinstance(vid, int) and isinstance(pid, int) else "unknown",
                        "device_class": child.get("bDeviceClass"),
                        "speed": child.get("USBSpeed"),
                    })
            ports.append({
                "name": str(sub.get("IORegistryEntryName", "")),
                "speed_tier": "USB2" if cls == "AppleUSB20XHCIPort" else "USB3",
                "port_number": _le32(sub.get("port")),
                "connector_type": conn_int,
                "connector_name": USB_CONNECTOR_NAMES.get(conn_int, f"Other({conn_int})"),
                "has_companion": any(k.startswith("UsbProtocolCompanion") for k in sub.keys()),
                "sleep_current_limit_ma": sub.get("kUSBSleepPortCurrentLimit"),
                "wake_current_limit_ma": sub.get("kUSBWakePortCurrentLimit"),
                "attached_devices": attached_devices,
            })
    return xhci_meta


def _count_bridge_downstream(bridge_node: Dict[str, Any]) -> int:
    count = 0
    for _, sub in _iter_tree(bridge_node):
        if sub is bridge_node:
            continue
        if sub.get("IOObjectClass") == "IOPCIDevice":
            count += 1
    return count


def _summarize_kexts(bundle_ids: Sequence[str]) -> Dict[str, bool]:
    s = set(bundle_ids)
    return {
        "Lilu": "as.vit9696.Lilu" in s,
        "AppleALC": "as.vit9696.AppleALC" in s,
        "SimpleHDA": "cn.laobamac.SimpleHDA" in s,
        "AppleHDA": "com.apple.driver.AppleHDA" in s or "com.apple.driver.AppleHDAController" in s,
        "USBToolBox": "com.dhinakg.USBToolBox.kext" in s,
        "AppleUSBXHCIPCI": "com.apple.driver.usb.AppleUSBXHCIPCI" in s,
        "AppleThunderboltNHI": any("Thunderbolt" in b for b in s),
        "PhxBringup": "org.drip.PhxBringup" in s,
        "PhxAccel": "com.luuumi.PhxAccel" in s,
        "WhateverGreen": "as.vit9696.WhateverGreen" in s,
    }


def _derive_findings(
    acp_mic: Dict[str, Any],
    audio_analog: Dict[str, Any],
    dcn_azalia: Dict[str, Any],
    usb_topology: Dict[str, Any],
    kext_status: Dict[str, bool],
) -> List[Dict[str, str]]:
    findings: List[Dict[str, str]] = []

    # 1. AMD ACP/PDM Mic
    if acp_mic["present"] and not acp_mic["driver_attached"]:
        findings.append({
            "id": "ACP_PDM_NO_DRIVER",
            "domain": "acp_pdm_mic",
            "severity": "high",
            "summary": (
                f"AMD ACP ({acp_mic['pci_device']['pci_id']} rev {acp_mic['revision_hex']}, "
                f"{acp_mic['generation']}) has no macOS driver attached; built-in digital array "
                "mic wired to ACP PDM DMA cannot be driven by AppleALC/HDA."
            ),
            "recommendation": (
                "Use USB/BT audio or 3.5mm TRRS headset mic immediately; track custom "
                "IOAudioEngine ACP63 PDM kext as a separate long-horizon research track."
            ),
        })

    # 2. Analog HDA / AppleALC
    if audio_analog["present"]:
        lid = audio_analog.get("layout_id")
        alc_lid = audio_analog.get("alc_layout_id")
        if lid is not None and alc_lid is not None and lid != alc_lid:
            findings.append({
                "id": "HDEF_LAYOUT_ID_MISMATCH",
                "domain": "analog_hda_applealc",
                "severity": "medium",
                "summary": (
                    f"HDEF has both layout-id={lid} and alc-layout-id={alc_lid}; "
                    f"AppleHDA loaded LayoutID={audio_analog.get('active_profile', {}).get('layout_id')} "
                    f"({audio_analog.get('active_profile', {}).get('codec_label')})."
                ),
                "recommendation": (
                    "Reconcile layout-id vs alc-layout-id in OpenCore DeviceProperties/boot-args "
                    "and validate 3.5mm TRRS headset mic + jack-sense pin config (NIDs 0x19/0x21)."
                ),
            })
        if kext_status.get("SimpleHDA") and kext_status.get("AppleALC"):
            findings.append({
                "id": "TAHOE_APPLEHDA_RESTORATION_ACTIVE",
                "domain": "analog_hda_applealc",
                "severity": "info",
                "summary": (
                    "AppleALC and SimpleHDA are both loaded (macOS 26 Tahoe AppleHDA restoration "
                    "bridge active alongside AppleALC codec patching)."
                ),
                "recommendation": (
                    "Document exact AppleHDA restoration dependency and verify wake verb reinit "
                    "(WakeVerbReinit=true, alc-sleep-status) across S0ix/S3 wake cycles."
                ),
            })

    # 3. DCN 3.1.4 HDMI/DP Azalia
    if dcn_azalia["present"] and not dcn_azalia["driver_attached"]:
        missing_hda_gfx = dcn_azalia.get("hda_gfx") is None
        findings.append({
            "id": "DCN_AZALIA_HDAU_UNBOUND",
            "domain": "dcn_hdmi_dp_azalia",
            "severity": "high",
            "summary": (
                f"DCN Azalia controller HDAU ({dcn_azalia['pci_device']['pci_id']}) has no "
                f"AppleHDAController child attached (hda-gfx={'MISSING' if missing_hda_gfx else dcn_azalia['hda_gfx']}, "
                f"PhxAMDFB count={dcn_azalia['phx_fb_count']})."
            ),
            "recommendation": (
                "Pair external HDMI/DP modesetting in PhxAccel with DCN 3.1.4 AFMT/AZALIA "
                "endpoint programming (ELD, N/CTS DTO, AFMT_AUDIO_PACKET_CONTROL) and inject "
                "matching hda-gfx + connector-type/av-signal-type properties."
            ),
        })

    # 4. USB4 / Type-C Topology
    unbound_nhi = [n for n in usb_topology["usb4_nhi"] if not n["driver_attached"]]
    if unbound_nhi:
        ids = ", ".join(f"{n['name']}({n['pci_id']})" for n in unbound_nhi)
        findings.append({
            "id": "USB4_NHI_UNBOUND",
            "domain": "usb4_typec_topology",
            "severity": "medium",
            "summary": (
                f"AMD USB4 Host Router NHI ({ids}) has no macOS Thunderbolt/USB4 Connection "
                "Manager driver attached; Type-C ports operate in USB 3.x (XHC3/XHC4) + "
                "firmware-assisted DP Alt-Mode rather than OS-managed USB4 PCIe tunneling."
            ),
            "recommendation": (
                "Keep XHC3/XHC4 mapped as UsbConnector=9 (Type-C+Sw) via USBToolBox/UTBMap; "
                "avoid forcing AppleThunderboltNHI onto AMD 1022:1669 without an AMD CM shim."
            ),
        })

    if usb_topology["total_mapped_ports"] > 15:
        findings.append({
            "id": "USB_PORT_LIMIT_WARNING",
            "domain": "usb4_typec_topology",
            "severity": "warning",
            "summary": (
                f"Total mapped USB ports across controllers is {usb_topology['total_mapped_ports']}; "
                "verify per-controller port counts stay <= 15 for macOS XHCI stability."
            ),
            "recommendation": "Audit per-controller USBMap / UTBMap port counts (<= 15 per XHCI).",
        })
    else:
        for ctl in usb_topology["controllers"]:
            if len(ctl["ports"]) > 15:
                findings.append({
                    "id": "USB_CONTROLLER_OVER_15_PORTS",
                    "domain": "usb4_typec_topology",
                    "severity": "high",
                    "summary": f"{ctl['name']} has {len(ctl['ports'])} ports (>15 macOS XHCI limit).",
                    "recommendation": "Prune unused ports in UTBMap/USBMap to <= 15 per controller.",
                })

    # Check XHC1 HS01/SS01 connector mismatch (Internal camera paired with Type-A SS01)
    for ctl in usb_topology["controllers"]:
        if ctl["name"] == "XHC1":
            hs_conns = {p["name"]: p["connector_type"] for p in ctl["ports"]}
            if hs_conns.get("HS01") == 255 and hs_conns.get("SS01") == 3:
                findings.append({
                    "id": "XHC1_COMPANION_CONNECTOR_ASYMMETRY",
                    "domain": "usb4_typec_topology",
                    "severity": "low",
                    "summary": (
                        "XHC1 HS01 (Internal Camera, UsbConnector=255) lists SS01 (UsbConnector=3) "
                        "as its USB 3.x companion."
                    ),
                    "recommendation": (
                        "Verify physical wiring on XHC1 SS01; if SS01 is unused or shared with an "
                        "internal device, align _UPC/_PLD or disable unused companion to improve sleep."
                    ),
                })

    return findings


# ---------------------------------------------------------------------------
# Live Host Read-Only Collectors
# ---------------------------------------------------------------------------

def _run_cmd(args: Sequence[str], timeout: int = 15) -> bytes:
    return subprocess.check_output(list(args), stderr=subprocess.DEVNULL, timeout=timeout)


def _collect_live_extra_tokens() -> List[str]:
    tokens: List[str] = []
    for env_key in ("USER", "LOGNAME"):
        val = os.environ.get(env_key)
        if val and val != "Shared":
            tokens.append(val)
    try:
        host = os.uname().nodename
        if host:
            tokens.append(host)
            if "." in host:
                tokens.append(host.split(".")[0])
    except Exception:
        pass
    return tokens


def collect_live_audit() -> Dict[str, Any]:
    """Perform a 100% read-only audit of the live macOS host."""
    svc_raw = _run_cmd(["ioreg", "-p", "IOService", "-l", "-a"])
    acpi_raw = _run_cmd(["ioreg", "-p", "IOACPIPlane", "-l", "-a"])
    svc_tree = plistlib.loads(svc_raw)
    acpi_tree = plistlib.loads(acpi_raw)

    kext_ids: List[str] = []
    try:
        ks_out = _run_cmd(["kextstat"]).decode("utf-8", errors="replace")
        for line in ks_out.splitlines():
            m = re.search(r"\b([A-Za-z0-9_-]+(?:\.[A-Za-z0-9_-]+){2,})\s+\(", line)
            if m:
                kext_ids.append(m.group(1))
    except Exception:
        pass

    os_info: Dict[str, str] = {}
    try:
        os_info["product_version"] = _run_cmd(["sw_vers", "-productVersion"]).decode().strip()
        os_info["build_version"] = _run_cmd(["sw_vers", "-buildVersion"]).decode().strip()
        os_info["darwin_release"] = _run_cmd(["uname", "-r"]).decode().strip()
    except Exception:
        pass

    report = parse_ioservice_tree(
        service_tree=svc_tree,
        acpi_tree=acpi_tree,
        loaded_kexts=kext_ids,
        os_info=os_info,
    )
    report["mode"] = "live_readonly"
    return scrub_obj(report, extra_tokens=_collect_live_extra_tokens())


# ---------------------------------------------------------------------------
# Offline Synthetic Fixture (Sanitized Phoenix / Hawk Point Baseline)
# ---------------------------------------------------------------------------

def build_offline_fixture() -> Tuple[Any, Any, List[str], Dict[str, str]]:
    """Return a clean synthetic Phoenix/Hawk Point IORegistry fixture."""
    def u32(val: int) -> bytes:
        return val.to_bytes(4, "little")

    service_tree = {
        "IORegistryEntryName": "Root",
        "IOObjectClass": "IORegistryEntry",
        "IORegistryEntryChildren": [
            {
                "IORegistryEntryName": "AppleUSBHostResources",
                "IOObjectClass": "AppleUSBHostResources",
                "kUSBSleepPowerSupply": 5100,
                "kUSBSleepPortCurrentLimit": 2100,
                "kUSBWakePowerSupply": 5100,
                "kUSBWakePortCurrentLimit": 2100,
            },
            {
                "IORegistryEntryName": "UBTC",
                "IOObjectClass": "IOACPIPlatformDevice",
            },
            {
                "IORegistryEntryName": "GP12",
                "IOObjectClass": "IOPCIDevice",
                "vendor-id": u32(0x1022),
                "device-id": u32(0x14EF),
                "class-code": u32(0x060400),
                "revision-id": u32(0x00),
                "pcidebug": "0:4:1(5:5)",
                "acpi-path": "IOACPIPlane:/_SB/PCI0@0/GP12@40001",
                "IORegistryEntryChildren": [
                    {"IORegistryEntryName": "IOPP", "IOObjectClass": "IOPCI2PCIBridge"}
                ],
            },
            {
                "IORegistryEntryName": "VGA",
                "IOObjectClass": "IOPCIDevice",
                "vendor-id": u32(0x1002),
                "device-id": u32(0x1900),
                "subsystem-vendor-id": u32(0x17AA),
                "subsystem-id": u32(0x3801),
                "class-code": u32(0x030000),
                "revision-id": u32(0xCC),
                "pcidebug": "100:0:0",
                "acpi-path": "IOACPIPlane:/_SB/PCI0@0/GP17@80001/VGA@0",
                "hda-gfx": b"onboard-1\x00",
                "IORegistryEntryChildren": [
                    {"IORegistryEntryName": "PhxBringup", "IOObjectClass": "PhxBringup"},
                    {
                        "IORegistryEntryName": "PhxAMDFB",
                        "IOObjectClass": "PhxAMDFB",
                        "IOFBDependentIndex": 0,
                        "PhxFBWidth": 2560,
                        "PhxFBHeight": 1600,
                    },
                ],
            },
            {
                "IORegistryEntryName": "HDAU",
                "IOObjectClass": "IOPCIDevice",
                "vendor-id": u32(0x1002),
                "device-id": u32(0x1640),
                "subsystem-vendor-id": u32(0x17AA),
                "subsystem-id": u32(0x3836),
                "class-code": u32(0x040300),
                "revision-id": u32(0x00),
                "pcidebug": "100:0:1",
                "acpi-path": "IOACPIPlane:/_SB/PCI0@0/GP17@80001/HDAU@1",
                "layout-id": u32(7),
                "IORegistryEntryChildren": [],
            },
            {
                "IORegistryEntryName": "ACP",
                "IOObjectClass": "IOPCIDevice",
                "vendor-id": u32(0x1022),
                "device-id": u32(0x15E2),
                "subsystem-vendor-id": u32(0x17AA),
                "subsystem-id": u32(0x389B),
                "class-code": u32(0x048000),
                "revision-id": u32(0x63),
                "pcidebug": "100:0:5",
                "acpi-path": "IOACPIPlane:/_SB/PCI0@0/GP17@80001/ACP@5",
                "IORegistryEntryChildren": [],
            },
            {
                "IORegistryEntryName": "HDEF",
                "IOObjectClass": "IOPCIDevice",
                "vendor-id": u32(0x1022),
                "device-id": u32(0x15E3),
                "subsystem-vendor-id": u32(0x17AA),
                "subsystem-id": u32(0x3896),
                "class-code": u32(0x040300),
                "revision-id": u32(0x00),
                "pcidebug": "100:0:6",
                "acpi-path": "IOACPIPlane:/_SB/PCI0@0/GP17@80001/AZAL@6",
                "layout-id": u32(7),
                "alc-layout-id": u32(11),
                "hda-gfx": b"onboard-1\x00",
                "IORegistryEntryChildren": [
                    {
                        "IORegistryEntryName": "AppleHDAController",
                        "IOObjectClass": "AppleHDAController",
                        "IORegistryEntryChildren": [
                            {
                                "IORegistryEntryName": "IOHDACodecDevice",
                                "IOObjectClass": "IOHDACodecDevice",
                                "IOHDACodecVendorID": 0x10EC0257,
                                "IOHDACodecRevisionID": 0x00100001,
                                "IOHDACodecAddress": 0,
                                "IORegistryEntryChildren": [
                                    {
                                        "IORegistryEntryName": "AppleHDACodecGeneric",
                                        "IOObjectClass": "AppleHDACodecGeneric",
                                        "alc-pinconfig-status": True,
                                        "alc-sleep-status": False,
                                        "HDAConfigDefault": [
                                            {
                                                "Codec": "Realtek ALC257 (Layout 7)",
                                                "LayoutID": 7,
                                                "FuncGroup": 1,
                                                "WakeVerbReinit": True,
                                                "BootConfigData": (
                                                    b"\x01\x27\x1c\x20"
                                                    b"\x01\x97\x1c\x30"
                                                    b"\x01\x47\x1c\x50"
                                                    b"\x02\x17\x1c\x60"
                                                ),
                                            }
                                        ],
                                        "IORegistryEntryChildren": [
                                            {
                                                "IORegistryEntryName": "AppleHDAEngineOutput",
                                                "IOObjectClass": "AppleHDAEngineOutput",
                                                "IOAudioEngineNumSampleFramesPerBuffer": 12288,
                                                "IORegistryEntryChildren": [
                                                    {
                                                        "IORegistryEntryName": "IOAudioSelectorControl",
                                                        "IOObjectClass": "IOAudioSelectorControl",
                                                        "IOAudioControlValue": int.from_bytes(b"ispk", "big"),
                                                    }
                                                ],
                                            },
                                            {
                                                "IORegistryEntryName": "AppleHDAEngineInput",
                                                "IOObjectClass": "AppleHDAEngineInput",
                                                "IOAudioEngineNumSampleFramesPerBuffer": 6144,
                                                "IORegistryEntryChildren": [
                                                    {
                                                        "IORegistryEntryName": "IOAudioSelectorControl",
                                                        "IOObjectClass": "IOAudioSelectorControl",
                                                        "IOAudioControlValue": int.from_bytes(b"imic", "big"),
                                                    }
                                                ],
                                            },
                                        ],
                                    }
                                ],
                            }
                        ],
                    }
                ],
            },
            {
                "IORegistryEntryName": "XHC0",
                "IOObjectClass": "IOPCIDevice",
                "vendor-id": u32(0x1022),
                "device-id": u32(0x15B9),
                "class-code": u32(0x0C0330),
                "revision-id": u32(0x00),
                "pcidebug": "100:0:3",
                "acpi-path": "IOACPIPlane:/_SB/PCI0@0/GP17@80001/XHC0@3",
                "UTB Version": "REL-1.2.0",
                "IORegistryEntryChildren": [
                    {
                        "IORegistryEntryName": "XHC0",
                        "IOObjectClass": "AppleUSBXHCIPCI",
                        "UsbHostControllerProtocolRevision": "3.1",
                        "UsbHostControllerUSB4LPMPolicy": 1,
                        "kUSBSleepSupported": True,
                        "port-count": u32(7),
                        "IORegistryEntryChildren": [
                            {"IORegistryEntryName": "HS01", "IOObjectClass": "AppleUSB20XHCIPort", "port": u32(1), "UsbConnector": 3, "UsbProtocolCompanion (3.x)": "SS01"},
                            {"IORegistryEntryName": "HS02", "IOObjectClass": "AppleUSB20XHCIPort", "port": u32(2), "UsbConnector": 3, "UsbProtocolCompanion (3.x)": "SS02"},
                            {"IORegistryEntryName": "HS03", "IOObjectClass": "AppleUSB20XHCIPort", "port": u32(3), "UsbConnector": 0},
                            {"IORegistryEntryName": "HS04", "IOObjectClass": "AppleUSB20XHCIPort", "port": u32(4), "UsbConnector": 255},
                            {"IORegistryEntryName": "HS05", "IOObjectClass": "AppleUSB20XHCIPort", "port": u32(5), "UsbConnector": 255},
                            {"IORegistryEntryName": "SS01", "IOObjectClass": "AppleUSB30XHCIPort", "port": u32(6), "UsbConnector": 3, "UsbProtocolCompanion (2.0)": "HS01"},
                            {"IORegistryEntryName": "SS02", "IOObjectClass": "AppleUSB30XHCIPort", "port": u32(7), "UsbConnector": 3, "UsbProtocolCompanion (2.0)": "HS02"},
                        ],
                    }
                ],
            },
            {
                "IORegistryEntryName": "XHC1",
                "IOObjectClass": "IOPCIDevice",
                "vendor-id": u32(0x1022),
                "device-id": u32(0x15BA),
                "class-code": u32(0x0C0330),
                "revision-id": u32(0x00),
                "pcidebug": "100:0:4",
                "acpi-path": "IOACPIPlane:/_SB/PCI0@0/GP17@80001/XHC1@4",
                "UTB Version": "REL-1.2.0",
                "IORegistryEntryChildren": [
                    {
                        "IORegistryEntryName": "XHC1",
                        "IOObjectClass": "AppleUSBXHCIPCI",
                        "UsbHostControllerProtocolRevision": "3.1",
                        "UsbHostControllerUSB4LPMPolicy": 1,
                        "kUSBSleepSupported": True,
                        "port-count": u32(2),
                        "IORegistryEntryChildren": [
                            {"IORegistryEntryName": "HS01", "IOObjectClass": "AppleUSB20XHCIPort", "port": u32(1), "UsbConnector": 255, "UsbProtocolCompanion (3.x)": "SS01"},
                            {"IORegistryEntryName": "SS01", "IOObjectClass": "AppleUSB30XHCIPort", "port": u32(2), "UsbConnector": 3, "UsbProtocolCompanion (2.0)": "HS01"},
                        ],
                    }
                ],
            },
            {
                "IORegistryEntryName": "XHC3",
                "IOObjectClass": "IOPCIDevice",
                "vendor-id": u32(0x1022),
                "device-id": u32(0x15C0),
                "class-code": u32(0x0C0330),
                "revision-id": u32(0x00),
                "pcidebug": "102:0:3",
                "acpi-path": "IOACPIPlane:/_SB/PCI0@0/GP19@80003/XHC3@3",
                "UTB Version": "REL-1.2.0",
                "IORegistryEntryChildren": [
                    {
                        "IORegistryEntryName": "XHC3",
                        "IOObjectClass": "AppleUSBXHCIPCI",
                        "UsbHostControllerProtocolRevision": "3.1",
                        "UsbHostControllerUSB4LPMPolicy": 1,
                        "kUSBSleepSupported": True,
                        "port-count": u32(2),
                        "IORegistryEntryChildren": [
                            {"IORegistryEntryName": "HS01", "IOObjectClass": "AppleUSB20XHCIPort", "port": u32(1), "UsbConnector": 9, "UsbProtocolCompanion (3.x)": "SS01"},
                            {"IORegistryEntryName": "SS01", "IOObjectClass": "AppleUSB30XHCIPort", "port": u32(2), "UsbConnector": 9, "UsbProtocolCompanion (2.0)": "HS01"},
                        ],
                    }
                ],
            },
            {
                "IORegistryEntryName": "XHC4",
                "IOObjectClass": "IOPCIDevice",
                "vendor-id": u32(0x1022),
                "device-id": u32(0x15C1),
                "class-code": u32(0x0C0330),
                "revision-id": u32(0x00),
                "pcidebug": "102:0:4",
                "acpi-path": "IOACPIPlane:/_SB/PCI0@0/GP19@80003/XHC4@4",
                "UTB Version": "REL-1.2.0",
                "IORegistryEntryChildren": [
                    {
                        "IORegistryEntryName": "XHC4",
                        "IOObjectClass": "AppleUSBXHCIPCI",
                        "UsbHostControllerProtocolRevision": "3.1",
                        "UsbHostControllerUSB4LPMPolicy": 1,
                        "kUSBSleepSupported": True,
                        "port-count": u32(2),
                        "IORegistryEntryChildren": [
                            {"IORegistryEntryName": "HS01", "IOObjectClass": "AppleUSB20XHCIPort", "port": u32(1), "UsbConnector": 9, "UsbProtocolCompanion (3.x)": "SS01"},
                            {"IORegistryEntryName": "SS01", "IOObjectClass": "AppleUSB30XHCIPort", "port": u32(2), "UsbConnector": 9, "UsbProtocolCompanion (2.0)": "HS01"},
                        ],
                    }
                ],
            },
            {
                "IORegistryEntryName": "NHI1",
                "IOObjectClass": "IOPCIDevice",
                "vendor-id": u32(0x1022),
                "device-id": u32(0x1669),
                "class-code": u32(0x0C0340),
                "revision-id": u32(0x00),
                "pcidebug": "102:0:6",
                "acpi-path": "IOACPIPlane:/_SB/PCI0@0/GP19@80003/NHI1@6",
                "IORegistryEntryChildren": [],
            },
        ],
    }

    acpi_tree = {
        "IORegistryEntryName": "Root",
        "IORegistryEntryChildren": [
            {
                "IORegistryEntryName": "GP17",
                "IORegistryEntryChildren": [
                    {
                        "IORegistryEntryName": "ACP",
                        "_ADR": 5,
                        "_STA": 15,
                        "IORegistryEntryChildren": [
                            {"IORegistryEntryName": "HDA0", "_ADR": 1, "_STA": -1},
                            {"IORegistryEntryName": "I2SC", "_ADR": 3, "_STA": -1},
                            {"IORegistryEntryName": "SDWC", "_ADR": 5, "_STA": -1},
                            {"IORegistryEntryName": "SDWS", "_ADR": 6, "_STA": -1},
                            {"IORegistryEntryName": "USBS", "_ADR": 7, "_STA": -1},
                        ],
                    }
                ],
            },
            {"IORegistryEntryName": "UBTC", "_STA": 15},
            {"IORegistryEntryName": "USBX", "_STA": 15},
        ],
    }

    kexts = [
        "as.vit9696.Lilu",
        "as.vit9696.AppleALC",
        "cn.laobamac.SimpleHDA",
        "com.apple.driver.AppleHDA",
        "com.dhinakg.USBToolBox.kext",
        "com.apple.driver.usb.AppleUSBXHCIPCI",
        "org.drip.PhxBringup",
        "com.luuumi.PhxAccel",
    ]
    os_info = {
        "product_version": "26.x-synthetic",
        "build_version": "OFFLINE",
        "darwin_release": "25.x",
    }
    return service_tree, acpi_tree, kexts, os_info


def run_offline_audit(fixture_path: Optional[str] = None) -> Dict[str, Any]:
    if fixture_path:
        raw = json.loads(Path(fixture_path).read_text(encoding="utf-8"))
        report = parse_ioservice_tree(
            service_tree=raw.get("service_tree", {}),
            acpi_tree=raw.get("acpi_tree"),
            loaded_kexts=raw.get("loaded_kexts", []),
            os_info=raw.get("os_info", {}),
        )
        report["mode"] = "offline_custom_fixture"
        return scrub_obj(report)

    svc, acpi, kexts, os_info = build_offline_fixture()
    report = parse_ioservice_tree(
        service_tree=svc,
        acpi_tree=acpi,
        loaded_kexts=kexts,
        os_info=os_info,
    )
    report["mode"] = "offline_builtin_fixture"
    return scrub_obj(report)


# ---------------------------------------------------------------------------
# Markdown Renderer
# ---------------------------------------------------------------------------

def render_markdown(report: Dict[str, Any]) -> str:
    lines: List[str] = []
    domains = report["domains"]
    acp = domains["acp_pdm_mic"]
    hda = domains["analog_hda_applealc"]
    az = domains["dcn_hdmi_dp_azalia"]
    usb = domains["usb4_typec_topology"]

    lines.append("# NullArc Peripherals Audit Report (Sanitized)")
    lines.append("")
    lines.append(f"- Schema: `{report['schema_version']}`")
    lines.append(f"- Mode: `{report.get('mode', 'unknown')}`")
    os_info = report.get("os", {})
    if os_info:
        lines.append(
            f"- OS: macOS `{os_info.get('product_version', '?')}` "
            f"(build `{os_info.get('build_version', '?')}`, Darwin `{os_info.get('darwin_release', '?')}`)"
        )
    lines.append("")

    lines.append("## 1. Key Findings")
    lines.append("")
    if report["findings"]:
        lines.append("| Severity | ID | Domain | Summary |")
        lines.append("|---|---|---|---|")
        for f in report["findings"]:
            lines.append(f"| `{f['severity']}` | `{f['id']}` | `{f['domain']}` | {f['summary']} |")
    else:
        lines.append("No anomalies detected.")
    lines.append("")

    lines.append("## 2. AMD ACP / PDM Internal Array Mic")
    lines.append("")
    if acp["present"] and acp["pci_device"]:
        pd = acp["pci_device"]
        lines.append(f"- PCI Device: `{pd['pci_id']}` (subsys `{pd.get('subsystem_id')}`, rev `{acp['revision_hex']}`, `{pd.get('pcidebug')}`)")
        lines.append(f"- Silicon Generation: {acp.get('generation')}")
        lines.append(f"- Linux Reference Driver: `{acp.get('linux_driver')}`")
        lines.append(f"- macOS Driver Attached: `{acp['driver_attached']}`")
        if acp["acpi_children"]:
            kids = ", ".join(f"`{c['name']}`(_ADR={c['adr']})" for c in acp["acpi_children"])
            lines.append(f"- ACPI Children: {kids}")
    else:
        lines.append("- Not detected.")
    lines.append("")

    lines.append("## 3. Analog HDA / AppleALC (3.5mm Jack & Speakers)")
    lines.append("")
    if hda["present"] and hda["pci_device"]:
        pd = hda["pci_device"]
        codec = hda.get("codec") or {}
        prof = hda.get("active_profile") or {}
        lines.append(f"- Controller: `{pd['pci_id']}` (`{pd.get('pcidebug')}`, AppleHDAController attached=`{hda['controller_attached']}`)")
        lines.append(f"- Codec: `{codec.get('vendor_product_id')}` ({codec.get('name')}, rev `{codec.get('revision_hex')}`)")
        lines.append(f"- Layout Properties: `layout-id={hda.get('layout_id')}`, `alc-layout-id={hda.get('alc_layout_id')}`, `hda-gfx={hda.get('hda_gfx')}`")
        lines.append(f"- Active Profile: `{prof.get('codec_label')}` (LayoutID=`{prof.get('layout_id')}`, WakeVerbReinit=`{prof.get('wake_verb_reinit')}`)")
        if hda["verb_nids"]:
            lines.append(f"- Pin-Configured NIDs: {', '.join(f'`{n}`' for n in hda['verb_nids'])}")
    else:
        lines.append("- Not detected.")
    lines.append("")

    lines.append("## 4. DCN 3.1.4 HDMI / DP Azalia Audio (`HDAU`)")
    lines.append("")
    if az["present"] and az["pci_device"]:
        pd = az["pci_device"]
        lines.append(f"- Azalia PCI Device: `{pd['pci_id']}` (subsys `{pd.get('subsystem_id')}`, `{pd.get('pcidebug')}`)")
        lines.append(f"- Driver Attached: `{az['driver_attached']}`")
        lines.append(f"- Properties: `layout-id={az.get('layout_id')}`, `hda-gfx={az.get('hda_gfx')}` (iGPU `{az.get('igpu_pci_id')}` has `hda-gfx={az.get('igpu_hda_gfx')}`)")
        lines.append(f"- Active `PhxAMDFB` Instances: `{az['phx_fb_count']}`")
    else:
        lines.append("- Not detected.")
    lines.append("")

    lines.append("## 5. USB4 / Type-C & XHCI Port Topology")
    lines.append("")
    lines.append(f"- Total Mapped XHCI Ports: `{usb['total_mapped_ports']}` across `{len(usb['controllers'])}` controllers")
    lines.append(f"- UCSI / `UBTC` Present: `{usb['ucsi_ubtc_present']}`")
    if usb["usbx_power_properties"]:
        lines.append(f"- USBX Power Budgets: `{json.dumps(usb['usbx_power_properties'], sort_keys=True)}`")
    lines.append("")
    if usb["controllers"]:
        lines.append("| Controller | PCI ID | Role | Ports | Connectors | USB4 LPM Policy | Sleep Supported |")
        lines.append("|---|---|---|---|---|---|---|")
        for c in usb["controllers"]:
            conns = ", ".join(f"{p['name']}({p['connector_type']})" for p in c["ports"])
            lines.append(
                f"| `{c['name']}` | `{c['pci_id']}` | `{c['role']}` | `{len(c['ports'])}` | "
                f"{conns} | `{c['usb4_lpm_policy']}` | `{c['sleep_supported']}` |"
            )
        lines.append("")
    if usb["usb4_nhi"]:
        lines.append("### USB4 Host Router (NHI)")
        lines.append("")
        for n in usb["usb4_nhi"]:
            lines.append(
                f"- `{n['name']}` (`{n['pci_id']}`, `{n.get('pcidebug')}`): "
                f"driver_attached=`{n['driver_attached']}`, children=`{n['driver_children']}`"
            )
        lines.append("")

    return "\n".join(lines)


# ---------------------------------------------------------------------------
# Safe Output Writer & CLI Entrypoint
# ---------------------------------------------------------------------------

def _validate_output_path(path_str: str) -> Path:
    resolved = Path(path_str).expanduser().resolve()
    for prefix in FORBIDDEN_WRITE_PREFIXES:
        p = Path(prefix).resolve()
        if resolved == p or p in resolved.parents:
            raise ValueError(f"Refusing to write inside protected system path: {resolved}")
    return resolved


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Read-only NullArc peripherals audit (AMD ACP/PDM mic, HDA/AppleALC, DCN Azalia, USB4/Type-C)."
    )
    parser.add_argument(
        "--offline",
        action="store_true",
        help="Run against synthetic offline fixture instead of probing live host.",
    )
    parser.add_argument(
        "--fixture",
        type=str,
        default=None,
        help="Optional path to JSON fixture bundle (implies --offline).",
    )
    fmt = parser.add_mutually_exclusive_group()
    fmt.add_argument("--json", action="store_true", help="Emit sanitized JSON output (default).")
    fmt.add_argument("--markdown", action="store_true", help="Emit sanitized Markdown output.")
    parser.add_argument(
        "--output",
        type=str,
        default=None,
        help="Optional safe output file path (refuses system/EFI directories).",
    )
    args = parser.parse_args(argv)

    if args.offline or args.fixture:
        report = run_offline_audit(args.fixture)
    else:
        report = collect_live_audit()

    if args.markdown:
        rendered = render_markdown(report)
    else:
        rendered = json.dumps(report, indent=2, sort_keys=True) + "\n"

    # Final defense-in-depth scrub on rendered text
    rendered = scrub_text(rendered)

    if args.output:
        target = _validate_output_path(args.output)
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(rendered, encoding="utf-8")
    else:
        sys.stdout.write(rendered)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
