#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR GPL-2.0-only
"""Read-only hardware probe and dynamic startup-config generator for NullArc.

Stdlib-only Python 3. Strictly read-only on the live macOS host:
  - Never modifies EFI, NVRAM, AuxKC, kexts, sysctls, or /Users/Shared/phx-v2/startup/.
  - Never submits GPU work or emits serial numbers, UUIDs, MACs, or host-private paths.
  - Mirrors the exact table definitions and invariants of src/common/phx_hw_profiles.c,
    src/common/phx_vram_policy.c, and src/common/phx_machine_quirks.c.

Modes:
  --detect                Probe current host via ioreg/sysctl (read-only).
  --simulate              Evaluate any target GPU/VRAM/RAM combo offline.
  --emit-startup-config   Generate a v2 startup-config JSON (expect_build: 36,
                          validated against tools/phx_v2_startup.py schema).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import plistlib
import subprocess
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

KIB = 1024
MIB = 1024 * 1024
GIB = 1024 * 1024 * 1024

PCI_VENDOR_AMD = 0x1002
LEGACY_BAR0_BYTES = 256 * MIB
MAX_SUPPORTED_VRAM_BYTES = 1 << 48
DEFAULT_INSTALL_ROOT = "/Users/Shared/phx-v2"
DEFAULT_PHXBOOT_OFF = "/Users/Shared/gpu/phxboot-off"
REQUIRED_KEXT_BUILD = 36

# Mirrors src/common/phx_hw_profiles.c
HW_PROFILES: Dict[int, Dict[str, Any]] = {
    0x15BF: {
        "family": "phoenix1",
        "support_tier": "SUPPORTED",
        "is_apu": True,
        "name": "AMD Radeon 780M Graphics (Phoenix1)",
        "gfx_target": "gfx1103",
        "gfx_ip": "11.0.1",
        "dcn_ip": "3.1.4",
        "vcn_ip": "4.0.2",
        "smu_ip": "13.0.4",
        "psp_ip": "13.0.4",
        "mmhub_ip": "3.0.1",
        "sdma_ip": "6.0.1",
        "num_se": 1,
        "num_sa_per_se": 2,
        "num_cu_per_sa": 6,
        "num_rb_pipes": 4,
        "cu_active_count": 12,
        "pc_lines": 1024,
        "fw": {
            "gc": "gc_11_0_1",
            "psp": "psp_13_0_4",
            "sdma": "sdma_6_0_1",
            "vcn": "vcn_4_0_2",
            "dcn": "dcn_3_1_4",
            "smu": "smu_13_0_4",
        },
        "caps": ["wave32", "wave64", "raytracing", "vcn_gpuvm", "vcn_av1_dec",
                 "vcn_av1_enc", "gfxoff", "ip_discovery", "dcn_deep_color",
                 "smu13_mailbox", "wmma"],
    },
    0x1900: {
        "family": "hawk_point",
        "support_tier": "SUPPORTED",
        "is_apu": True,
        "name": "AMD Radeon 780M Graphics (Hawk Point)",
        "gfx_target": "gfx1103",
        "gfx_ip": "11.0.1",
        "dcn_ip": "3.1.4",
        "vcn_ip": "4.0.2",
        "smu_ip": "13.0.4",
        "psp_ip": "13.0.4",
        "mmhub_ip": "3.0.1",
        "sdma_ip": "6.0.1",
        "num_se": 1,
        "num_sa_per_se": 2,
        "num_cu_per_sa": 6,
        "num_rb_pipes": 4,
        "cu_active_count": 12,
        "pc_lines": 1024,
        "fw": {
            "gc": "gc_11_0_1",
            "psp": "psp_13_0_4",
            "sdma": "sdma_6_0_1",
            "vcn": "vcn_4_0_2",
            "dcn": "dcn_3_1_4",
            "smu": "smu_13_0_4",
        },
        "caps": ["wave32", "wave64", "raytracing", "vcn_gpuvm", "vcn_av1_dec",
                 "vcn_av1_enc", "gfxoff", "ip_discovery", "dcn_deep_color",
                 "smu13_mailbox", "wmma"],
    },
    0x15C8: {
        "family": "phoenix2",
        "support_tier": "EXPERIMENTAL",
        "is_apu": True,
        "name": "AMD Radeon 740M Graphics (Phoenix2)",
        "gfx_target": "gfx1103",
        "gfx_ip": "11.0.4",
        "dcn_ip": "3.1.4",
        "vcn_ip": "4.0.2",
        "smu_ip": "13.0.11",
        "psp_ip": "13.0.11",
        "mmhub_ip": "3.0.1",
        "sdma_ip": "6.0.1",
        "num_se": 1,
        "num_sa_per_se": 2,
        "num_cu_per_sa": 4,
        "num_rb_pipes": 2,
        "cu_active_count": 4,
        "pc_lines": 1024,
        "fw": {
            "gc": "gc_11_0_4",
            "psp": "psp_13_0_11",
            "sdma": "sdma_6_0_1",
            "vcn": "vcn_4_0_2",
            "dcn": "dcn_3_1_4",
            "smu": "smu_13_0_11",
        },
        "caps": ["wave32", "wave64", "raytracing", "vcn_gpuvm", "vcn_av1_dec",
                 "vcn_av1_enc", "gfxoff", "ip_discovery", "dcn_deep_color",
                 "smu13_mailbox", "wmma"],
    },
    0x1901: {
        "family": "phoenix2",
        "support_tier": "EXPERIMENTAL",
        "is_apu": True,
        "name": "AMD Radeon 740M Graphics (Hawk Point 2)",
        "gfx_target": "gfx1103",
        "gfx_ip": "11.0.4",
        "dcn_ip": "3.1.4",
        "vcn_ip": "4.0.2",
        "smu_ip": "13.0.11",
        "psp_ip": "13.0.11",
        "mmhub_ip": "3.0.1",
        "sdma_ip": "6.0.1",
        "num_se": 1,
        "num_sa_per_se": 2,
        "num_cu_per_sa": 4,
        "num_rb_pipes": 2,
        "cu_active_count": 4,
        "pc_lines": 1024,
        "fw": {
            "gc": "gc_11_0_4",
            "psp": "psp_13_0_11",
            "sdma": "sdma_6_0_1",
            "vcn": "vcn_4_0_2",
            "dcn": "dcn_3_1_4",
            "smu": "smu_13_0_11",
        },
        "caps": ["wave32", "wave64", "raytracing", "vcn_gpuvm", "vcn_av1_dec",
                 "vcn_av1_enc", "gfxoff", "ip_discovery", "dcn_deep_color",
                 "smu13_mailbox", "wmma"],
    },
    0x150E: {
        "family": "strix_point",
        "support_tier": "PLANNED",
        "is_apu": True,
        "name": "AMD Radeon 890M Graphics (Strix Point)",
        "gfx_target": "gfx1150",
        "gfx_ip": "11.5.0",
        "dcn_ip": "3.5.0",
        "vcn_ip": "4.0.5",
        "smu_ip": "14.0.0",
        "psp_ip": "14.0.0",
        "mmhub_ip": "3.3.0",
        "sdma_ip": "6.1.0",
        "num_se": 1,
        "num_sa_per_se": 2,
        "num_cu_per_sa": 8,
        "num_rb_pipes": 4,
        "cu_active_count": 16,
        "pc_lines": 1024,
        "fw": {
            "gc": "gc_11_5_0",
            "psp": "psp_14_0_0",
            "sdma": "sdma_6_1_0",
            "vcn": "vcn_4_0_5",
            "dcn": "dcn_3_5_0",
            "smu": "smu_14_0_0",
        },
        "caps": ["wave32", "wave64", "raytracing", "vcn_gpuvm", "vcn_av1_dec",
                 "vcn_av1_enc", "gfxoff", "ip_discovery", "dcn_deep_color",
                 "smu14_mailbox", "wmma"],
    },
    0x1586: {
        "family": "strix_halo",
        "support_tier": "PLANNED",
        "is_apu": True,
        "name": "AMD Radeon 8060S Graphics (Strix Halo)",
        "gfx_target": "gfx1151",
        "gfx_ip": "11.5.1",
        "dcn_ip": "3.5.1",
        "vcn_ip": "4.0.5",
        "smu_ip": "14.0.0",
        "psp_ip": "14.0.4",
        "mmhub_ip": "3.3.0",
        "sdma_ip": "6.1.1",
        "num_se": 2,
        "num_sa_per_se": 2,
        "num_cu_per_sa": 10,
        "num_rb_pipes": 8,
        "cu_active_count": 40,
        "pc_lines": 1024,
        "fw": {
            "gc": "gc_11_5_1",
            "psp": "psp_14_0_4",
            "sdma": "sdma_6_1_1",
            "vcn": "vcn_4_0_5",
            "dcn": "dcn_3_5_1",
            "smu": "smu_14_0_0",
        },
        "caps": ["wave32", "wave64", "raytracing", "vcn_gpuvm", "vcn_av1_dec",
                 "vcn_av1_enc", "gfxoff", "ip_discovery", "dcn_deep_color",
                 "smu14_mailbox", "wmma"],
    },
    0x1114: {
        "family": "krackan_point",
        "support_tier": "PLANNED",
        "is_apu": True,
        "name": "AMD Radeon 860M Graphics (Krackan Point)",
        "gfx_target": "gfx1152",
        "gfx_ip": "11.5.2",
        "dcn_ip": "3.5.0",
        "vcn_ip": "4.0.5",
        "smu_ip": "14.0.1",
        "psp_ip": "14.0.1",
        "mmhub_ip": "3.3.1",
        "sdma_ip": "6.1.2",
        "num_se": 1,
        "num_sa_per_se": 2,
        "num_cu_per_sa": 4,
        "num_rb_pipes": 4,
        "cu_active_count": 8,
        "pc_lines": 1024,
        "fw": {
            "gc": "gc_11_5_2",
            "psp": "psp_14_0_1",
            "sdma": "sdma_6_1_2",
            "vcn": "vcn_4_0_5",
            "dcn": "dcn_3_5_0",
            "smu": "smu_14_0_1",
        },
        "caps": ["wave32", "wave64", "raytracing", "vcn_gpuvm", "vcn_av1_dec",
                 "vcn_av1_enc", "gfxoff", "ip_discovery", "dcn_deep_color",
                 "smu14_mailbox", "wmma"],
    },
    0x744C: {
        "family": "navi31",
        "support_tier": "PLANNED",
        "is_apu": False,
        "name": "AMD Radeon RX 7900 XTX (Navi 31)",
        "gfx_target": "gfx1100",
        "gfx_ip": "11.0.0",
        "dcn_ip": "3.2.0",
        "vcn_ip": "4.0.0",
        "smu_ip": "13.0.0",
        "psp_ip": "13.0.0",
        "mmhub_ip": "3.0.0",
        "sdma_ip": "6.0.0",
        "num_se": 6,
        "num_sa_per_se": 2,
        "num_cu_per_sa": 8,
        "num_rb_pipes": 24,
        "cu_active_count": 96,
        "pc_lines": 4096,
        "fw": {
            "gc": "gc_11_0_0",
            "psp": "psp_13_0_0",
            "sdma": "sdma_6_0_0",
            "vcn": "vcn_4_0_0",
            "dcn": "dcn_3_2_0",
            "smu": "smu_13_0_0",
        },
        "caps": ["wave32", "wave64", "raytracing", "vcn_gpuvm", "vcn_av1_dec",
                 "vcn_av1_enc", "rebar_capable", "gfxoff", "ip_discovery",
                 "dcn_deep_color", "smu13_mailbox", "wmma"],
    },
    0x747E: {
        "family": "navi32",
        "support_tier": "PLANNED",
        "is_apu": False,
        "name": "AMD Radeon RX 7800 XT (Navi 32)",
        "gfx_target": "gfx1101",
        "gfx_ip": "11.0.3",
        "dcn_ip": "3.2.0",
        "vcn_ip": "4.0.0",
        "smu_ip": "13.0.10",
        "psp_ip": "13.0.10",
        "mmhub_ip": "3.0.0",
        "sdma_ip": "6.0.3",
        "num_se": 3,
        "num_sa_per_se": 2,
        "num_cu_per_sa": 10,
        "num_rb_pipes": 16,
        "cu_active_count": 60,
        "pc_lines": 2048,
        "fw": {
            "gc": "gc_11_0_3",
            "psp": "psp_13_0_10",
            "sdma": "sdma_6_0_3",
            "vcn": "vcn_4_0_0",
            "dcn": "dcn_3_2_0",
            "smu": "smu_13_0_10",
        },
        "caps": ["wave32", "wave64", "raytracing", "vcn_gpuvm", "vcn_av1_dec",
                 "vcn_av1_enc", "rebar_capable", "gfxoff", "ip_discovery",
                 "dcn_deep_color", "smu13_mailbox", "wmma"],
    },
    0x7480: {
        "family": "navi33",
        "support_tier": "PLANNED",
        "is_apu": False,
        "name": "AMD Radeon RX 7600 (Navi 33)",
        "gfx_target": "gfx1102",
        "gfx_ip": "11.0.2",
        "dcn_ip": "3.2.1",
        "vcn_ip": "4.0.4",
        "smu_ip": "13.0.7",
        "psp_ip": "13.0.7",
        "mmhub_ip": "3.0.2",
        "sdma_ip": "6.0.2",
        "num_se": 2,
        "num_sa_per_se": 2,
        "num_cu_per_sa": 8,
        "num_rb_pipes": 8,
        "cu_active_count": 32,
        "pc_lines": 1024,
        "fw": {
            "gc": "gc_11_0_2",
            "psp": "psp_13_0_7",
            "sdma": "sdma_6_0_2",
            "vcn": "vcn_4_0_4",
            "dcn": "dcn_3_2_1",
            "smu": "smu_13_0_7",
        },
        "caps": ["wave32", "wave64", "raytracing", "vcn_gpuvm", "vcn_av1_dec",
                 "vcn_av1_enc", "rebar_capable", "gfxoff", "ip_discovery",
                 "dcn_deep_color", "smu13_mailbox", "wmma"],
    },
}


def _is_pow2(val: int) -> bool:
    return val > 0 and (val & (val - 1)) == 0


def _align_down(val: int, align: int) -> int:
    return val & ~(align - 1)


def lookup_hw_profile(vendor_id: int, device_id: int, rev_id: Optional[int] = None,
                      cu_count: Optional[int] = None) -> Optional[Dict[str, Any]]:
    if vendor_id != PCI_VENDOR_AMD or device_id not in HW_PROFILES:
        return None
    p = json.loads(json.dumps(HW_PROFILES[device_id]))
    p["vendor_id"] = f"0x{vendor_id:04x}"
    p["device_id"] = f"0x{device_id:04x}"
    p["rev_id"] = f"0x{rev_id & 0xFF:02x}" if rev_id is not None else "any"

    if device_id in (0x15BF, 0x1900):
        is_hawk = (device_id == 0x1900)
        suffix = "Hawk Point" if is_hawk else "Phoenix1"
        if cu_count is not None and cu_count > 0:
            p["cu_active_count"] = cu_count
            if cu_count <= 4:
                p["name"] = f"AMD Radeon 740M Graphics ({suffix})"
                p["num_rb_pipes"] = 2
            elif cu_count <= 8:
                p["name"] = f"AMD Radeon 760M Graphics ({suffix})"
        elif rev_id is not None and (rev_id & 0xFF) in (0x05, 0x06, 0xC2, 0xC3, 0xCA, 0xCB):
            p["cu_active_count"] = 8
            p["name"] = f"AMD Radeon 760M Graphics ({suffix})"
    elif device_id == 0x150E and cu_count is not None and cu_count > 0:
        p["cu_active_count"] = cu_count
        if cu_count <= 12:
            p["name"] = "AMD Radeon 880M Graphics (Strix Point)"
    elif device_id == 0x744C:
        if cu_count is not None and cu_count > 0:
            p["cu_active_count"] = cu_count
            if cu_count <= 80:
                p["name"] = "AMD Radeon RX 7900 GRE (Navi 31)"
            elif cu_count <= 84:
                p["name"] = "AMD Radeon RX 7900 XT (Navi 31)"
        elif rev_id in (0xC9, 0xCA, 0xCC):
            p["cu_active_count"] = 84
            p["name"] = "AMD Radeon RX 7900 XT (Navi 31)"
        elif rev_id == 0xCF:
            p["cu_active_count"] = 80
            p["name"] = "AMD Radeon RX 7900 GRE (Navi 31)"
    elif device_id == 0x747E:
        if cu_count is not None and cu_count > 0:
            p["cu_active_count"] = cu_count
            if cu_count <= 54:
                p["name"] = "AMD Radeon RX 7700 XT (Navi 32)"
        elif rev_id == 0xCF:
            p["cu_active_count"] = 54
            p["name"] = "AMD Radeon RX 7700 XT (Navi 32)"
    elif device_id == 0x7480 and rev_id is not None:
        if rev_id == 0xC0:
            p["name"] = "AMD Radeon RX 7600M XT (Navi 33)"
        elif rev_id == 0xC3:
            p["cu_active_count"] = 28
            p["name"] = "AMD Radeon RX 7600M (Navi 33)"
        elif rev_id == 0xCF:
            p["name"] = "AMD Radeon RX 7600 XT (Navi 33)"

    return p


def _reg(offset: int, size: int) -> Dict[str, Any]:
    return {
        "offset": f"0x{offset:08x}",
        "bytes": size,
        "mib": round(size / MIB, 3),
    }


def _compute_wired_cap(is_apu: bool, vram_bytes: int, sys_ram_bytes: int) -> int:
    if sys_ram_bytes == 0:
        if not is_apu:
            return 4 * GIB
        if vram_bytes < 1 * GIB:
            return 2 * GIB
        if vram_bytes < 2 * GIB:
            return 4 * GIB
        return 6 * GIB
    avail = sys_ram_bytes - vram_bytes if (is_apu and sys_ram_bytes > vram_bytes) else sys_ram_bytes
    quarter = max(_align_down(avail // 4, 2 * MIB), 512 * MIB)
    if is_apu:
        if vram_bytes < 1 * GIB:
            return min(quarter, 3 * GIB)
        if vram_bytes < 2 * GIB:
            return min(quarter, 4 * GIB)
        if sys_ram_bytes >= 64 * GIB:
            return min(quarter, 12 * GIB)
        return min(quarter, 6 * GIB)
    return min(quarter, 8 * GIB)


def compute_vram_plan(is_apu: bool, total_vram_bytes: int, bar0_bytes: Optional[int],
                      system_ram_bytes: int) -> Dict[str, Any]:
    if bar0_bytes is None:
        if is_apu:
            bar0_bytes = LEGACY_BAR0_BYTES
        else:
            p2 = LEGACY_BAR0_BYTES
            while p2 < total_vram_bytes:
                p2 <<= 1
            bar0_bytes = p2

    def err(code: str, tier: str = "NONE", warnings: Optional[List[str]] = None) -> Dict[str, Any]:
        return {
            "status": code,
            "tier": tier,
            "is_apu": is_apu,
            "total_vram_mib": total_vram_bytes // MIB,
            "bar0_mib": bar0_bytes // MIB,
            "warnings": warnings or [],
            "regions": {},
        }

    if (total_vram_bytes > MAX_SUPPORTED_VRAM_BYTES or
            bar0_bytes > MAX_SUPPORTED_VRAM_BYTES or
            system_ram_bytes > MAX_SUPPORTED_VRAM_BYTES):
        return err("ERR_OVERFLOW")
    if total_vram_bytes % (4 * KIB) != 0:
        return err("ERR_INVALID_ARG")
    if total_vram_bytes < 256 * MIB:
        return err("ERR_VRAM_TOO_SMALL")
    if bar0_bytes < LEGACY_BAR0_BYTES or not _is_pow2(bar0_bytes):
        return err("ERR_BAR0_TOO_SMALL")
    if is_apu and system_ram_bytes > 0:
        if system_ram_bytes <= total_vram_bytes or (system_ram_bytes - total_vram_bytes) < 2 * GIB:
            return err("ERR_SYS_RAM_TOO_SMALL")

    wired_cap = _compute_wired_cap(is_apu, total_vram_bytes, system_ram_bytes)
    gtt_cap = max(_align_down(wired_cap // 2, 2 * MIB), 256 * MIB)
    warnings: List[str] = []
    regions: Dict[str, Any] = {
        "console_fb": _reg(0x00000000, 0x00FA0000),
        "cursor": _reg(0x00FC0000, 0x00020000),
        "fw_rings": _reg(0x01100000, 0x00200000),
        "gart_boot": _reg(0x02400000, 0x00200000),
        "fw_staging": _reg(0x04000000, 0x01000000),
        "psp_tmr": _reg(0x08000000, 0x04000000),
        "vcn_windows": _reg(0x0C400000, 0x00200000),
    }

    if is_apu:
        is_full_rebar = bar0_bytes >= total_vram_bytes
        if total_vram_bytes < 512 * MIB:
            tier = "APU_MINIMAL_256M"
            high_uma = False
            vcn_gpuvm_pref = True
            warnings.extend(["TIGHT_BUDGET", "NO_HIGH_UMA", "VCN_GPUVM_PREFERRED", "SCALED_FB_OMITTED"])
            top_sz = 64 * KIB
            top_off = total_vram_bytes - top_sz
            regions["top_reserve"] = _reg(top_off, top_sz)
            arena_avail = _align_down(top_off - 0x0C600000, 2 * MIB)
            vcn_mode = "NONE"
            if arena_avail >= 16 * MIB:
                regions["vcn_arena"] = _reg(0x0C600000, min(arena_avail, 56 * MIB))
                vcn_mode = "BAR0_58M_FALLBACK"
        elif total_vram_bytes < 1 * GIB:
            tier = "APU_512M"
            high_uma = True
            vcn_gpuvm_pref = True
            warnings.extend(["TIGHT_BUDGET", "VCN_GPUVM_PREFERRED"])
            regions["scaled_fb"] = _reg(0x05000000, 0x03000000)
            regions["vcn_arena"] = _reg(0x0C600000, 58 * MIB)
            vcn_mode = "BAR0_58M_FALLBACK"
            top_off = total_vram_bytes - 64 * MIB
            regions["top_reserve"] = _reg(top_off, 64 * MIB)
            regions["pilot_window"] = _reg(LEGACY_BAR0_BYTES, 32 * MIB)
            pool_off = LEGACY_BAR0_BYTES + 32 * MIB
            rem = _align_down(top_off - pool_off, 2 * MIB)
            if rem > 0:
                regions["gpuvm_pool"] = _reg(pool_off, rem)
        else:
            if total_vram_bytes < 2 * GIB:
                tier = "APU_1G"
                vcn_gpuvm_pref = True
                warnings.append("VCN_GPUVM_PREFERRED")
                vcn_sz = 64 * MIB
                vcn_mode = "UMA_64M"
            elif total_vram_bytes < 4 * GIB:
                tier = "APU_2G"
                vcn_gpuvm_pref = False
                vcn_sz = 128 * MIB
                vcn_mode = "UMA_128M"
            else:
                tier = "APU_4G_PLUS"
                vcn_gpuvm_pref = False
                vcn_sz = 128 * MIB
                vcn_mode = "UMA_128M"
            high_uma = True
            regions["scaled_fb"] = _reg(0x05000000, 0x03000000)
            top_off = total_vram_bytes - 64 * MIB
            regions["top_reserve"] = _reg(top_off, 64 * MIB)
            regions["pilot_window"] = _reg(LEGACY_BAR0_BYTES, 64 * MIB)
            vcn_off = LEGACY_BAR0_BYTES + 64 * MIB
            regions["vcn_arena"] = _reg(vcn_off, vcn_sz)
            pool_off = vcn_off + vcn_sz
            regions["gpuvm_pool"] = _reg(pool_off, _align_down(top_off - pool_off, 2 * MIB))
        return {
            "status": "OK",
            "tier": tier,
            "is_apu": True,
            "is_full_rebar": is_full_rebar,
            "small_bar_detected": False,
            "high_uma_enabled": high_uma,
            "vcn_gpuvm_preferred": vcn_gpuvm_pref,
            "vcn_arena_mode": vcn_mode,
            "total_vram_mib": total_vram_bytes // MIB,
            "bar0_mib": bar0_bytes // MIB,
            "system_ram_gib": round(system_ram_bytes / GIB, 2) if system_ram_bytes else 0,
            "wired_budget_cap_mib": wired_cap // MIB,
            "gtt_cap_mib": gtt_cap // MIB,
            "warnings": warnings,
            "regions": regions,
        }

    # Discrete GPU
    if total_vram_bytes < 4 * GIB:
        return err("ERR_VRAM_TOO_SMALL")
    if bar0_bytes <= LEGACY_BAR0_BYTES and total_vram_bytes > LEGACY_BAR0_BYTES:
        return err("ERR_SMALL_BAR_DGPU", tier="DGPU_SMALL_BAR",
                   warnings=["SMALL_BAR_UNSUPPORTED"])

    is_full_rebar = bar0_bytes >= total_vram_bytes
    if not is_full_rebar:
        warnings.append("PARTIAL_REBAR")
    regions["scaled_fb"] = _reg(0x05000000, 0x03000000)
    top_off = total_vram_bytes - 64 * MIB
    regions["top_reserve"] = _reg(top_off, 64 * MIB)
    regions["vcn_arena"] = _reg(LEGACY_BAR0_BYTES, 128 * MIB)
    pool_off = LEGACY_BAR0_BYTES + 128 * MIB
    regions["gpuvm_pool"] = _reg(pool_off, _align_down(top_off - pool_off, 2 * MIB))
    return {
        "status": "OK",
        "tier": "DGPU_REBAR",
        "is_apu": False,
        "is_full_rebar": is_full_rebar,
        "small_bar_detected": False,
        "high_uma_enabled": False,
        "vcn_gpuvm_preferred": False,
        "vcn_arena_mode": "DEDICATED_128M",
        "total_vram_mib": total_vram_bytes // MIB,
        "bar0_mib": bar0_bytes // MIB,
        "system_ram_gib": round(system_ram_bytes / GIB, 2) if system_ram_bytes else 0,
        "wired_budget_cap_mib": wired_cap // MIB,
        "gtt_cap_mib": gtt_cap // MIB,
        "warnings": warnings,
        "regions": regions,
    }


def match_machine_quirk(board_vendor: str = "", board_product: str = "",
                        subsys_vendor: int = 0, subsys_device: int = 0,
                        edid_vendor: int = 0, edid_product: int = 0,
                        edid_width_mm: int = 0, edid_height_mm: int = 0) -> Dict[str, Any]:
    matched_tb = (
        (subsys_vendor == 0x17AA and subsys_device == 0x3801) or
        ("lenovo" in board_vendor.lower() and "thinkbook 16 g6" in board_product.lower())
    )
    if matched_tb:
        quirk: Dict[str, Any] = {
            "id": "NULLARC_QUIRK_THINKBOOK_16_G6_PLUS_AHP",
            "matched_specific": True,
            "profile_name": "Lenovo ThinkBook 16 G6+ AHP",
            "flags": [
                "EC_STAPM_CLIFF",
                "PANEL_EDID_MM_FALLBACK",
                "PANEL_EDID_FE_NAME",
                "DML_2560X1600_120HZ",
                "DYTC_EC_MANAGED",
            ],
            "ec_stapm_cliff_watts": 50,
            "recommended_cppc_max": 160,
            "recommended_cppc_epp": 160,
            "min_safe_cppc_epp": 96,
            "panel_edid_override_mm": {"width_mm": 344, "height_mm": 215},
        }
        panel_is_csot = edid_product == 0x1615 and edid_vendor in (0x0E6F, 0x0E14)
        if edid_width_mm > 0 and edid_height_mm > 0:
            quirk["effective_panel_mm"] = {"width_mm": edid_width_mm, "height_mm": edid_height_mm}
            quirk["panel_override_applied"] = False
        elif panel_is_csot:
            quirk["effective_panel_mm"] = {"width_mm": 344, "height_mm": 215}
            quirk["panel_override_applied"] = True
        else:
            quirk["effective_panel_mm"] = {"width_mm": edid_width_mm, "height_mm": edid_height_mm}
            quirk["panel_override_applied"] = False
        return quirk

    return {
        "id": "NULLARC_QUIRK_GENERIC",
        "matched_specific": False,
        "profile_name": "Generic RDNA3/3.5 Host",
        "flags": [],
        "ec_stapm_cliff_watts": 0,
        "recommended_cppc_max": -2,
        "recommended_cppc_epp": 128,
        "min_safe_cppc_epp": 96,
        "panel_edid_override_mm": {"width_mm": 0, "height_mm": 0},
        "effective_panel_mm": {"width_mm": edid_width_mm, "height_mm": edid_height_mm},
        "panel_override_applied": False,
    }


def _run_ro(cmd: List[str]) -> Optional[bytes]:
    try:
        res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                             timeout=5, check=False)
        return res.stdout if res.returncode == 0 else None
    except (OSError, subprocess.SubprocessError):
        return None


def _parse_edid_mm(edid: bytes) -> Tuple[int, int]:
    if len(edid) < 128 or edid[:8] != b"\x00\xff\xff\xff\xff\xff\xff\x00":
        return 0, 0
    # Prefer first DTD millimetre fields (bytes 54..71)
    for off in (54, 72, 90, 108):
        pixclk = edid[off] | (edid[off + 1] << 8)
        if pixclk != 0:
            w_mm = edid[off + 12] | ((edid[off + 14] & 0xF0) << 4)
            h_mm = edid[off + 13] | ((edid[off + 14] & 0x0F) << 8)
            if w_mm > 0 and h_mm > 0:
                return w_mm, h_mm
    # Fallback to basic display parameters (cm * 10)
    if edid[21] > 0 and edid[22] > 0:
        return edid[21] * 10, edid[22] * 10
    return 0, 0


def _read_boot_args() -> str:
    raw = _run_ro(["/usr/sbin/nvram", "boot-args"])
    if not raw:
        return ""
    text = raw.decode("utf-8", errors="replace")
    return text.split("\t", 1)[1].rstrip("\n") if "\t" in text else ""


def detect_host() -> Dict[str, Any]:
    """Read-only probe of local macOS host (zero PII/serials/UUIDs emitted)."""
    ram_bytes = 0
    raw_ram = _run_ro(["/usr/sbin/sysctl", "-n", "hw.memsize"])
    if raw_ram:
        try:
            ram_bytes = int(raw_ram.decode().strip())
        except ValueError:
            ram_bytes = 0

    cpu_brand = ""
    raw_cpu = _run_ro(["/usr/sbin/sysctl", "-n", "machdep.cpu.brand_string"])
    if raw_cpu:
        cpu_brand = raw_cpu.decode("utf-8", errors="replace").strip()

    vendor_id = 0
    device_id = 0
    subsys_vendor = 0
    subsys_device = 0
    rev_id: Optional[int] = None

    raw_pci = _run_ro(["/usr/sbin/ioreg", "-r", "-c", "IOPCIDevice", "-d", "1", "-a"])
    if raw_pci:
        try:
            nodes = plistlib.loads(raw_pci)
            for n in nodes:
                v = n.get("vendor-id", b"")
                cc = n.get("class-code", b"")
                if v == b"\x02\x10\x00\x00" and len(cc) >= 3 and cc[2] == 0x03:
                    vendor_id = int.from_bytes(v, "little")
                    device_id = int.from_bytes(n.get("device-id", b""), "little")
                    subsys_vendor = int.from_bytes(n.get("subsystem-vendor-id", b""), "little")
                    subsys_device = int.from_bytes(n.get("subsystem-id", b""), "little")
                    if "revision-id" in n:
                        rev_id = int.from_bytes(n["revision-id"], "little") & 0xFF
                    break
        except Exception:
            pass

    vram_bytes = 0
    bar0_bytes: Optional[int] = None
    raw_phx = _run_ro(["/usr/sbin/ioreg", "-r", "-n", "PhxBringup", "-d", "1", "-a"])
    if raw_phx:
        try:
            nodes = plistlib.loads(raw_phx)
            if nodes:
                n = nodes[0]
                vram_bytes = int(n.get("phx-fb-size", 0))
                aper = int(n.get("phx-fb-aper-len", 0))
                if aper > 0:
                    bar0_bytes = aper
        except Exception:
            pass

    edid_vendor = 0
    edid_product = 0
    edid_w_mm = 0
    edid_h_mm = 0
    raw_disp = _run_ro(["/usr/sbin/ioreg", "-r", "-c", "AppleBacklightDisplay", "-a"])
    if raw_disp:
        try:
            nodes = plistlib.loads(raw_disp)
            stack = list(nodes)
            while stack:
                n = stack.pop()
                if "DisplayVendorID" in n or "IODisplayEDID" in n:
                    edid_vendor = int(n.get("DisplayVendorID", 0))
                    edid_product = int(n.get("DisplayProductID", 0))
                    edid = n.get("IODisplayEDID", b"")
                    if isinstance(edid, (bytes, bytearray)):
                        edid_w_mm, edid_h_mm = _parse_edid_mm(bytes(edid))
                    break
                stack.extend(n.get("IORegistryEntryChildren", []))
        except Exception:
            pass

    board_vendor = ""
    board_product = ""
    raw_plat = _run_ro(["/usr/sbin/ioreg", "-r", "-c", "IOPlatformExpertDevice", "-d", "1", "-a"])
    if raw_plat:
        try:
            nodes = plistlib.loads(raw_plat)
            if nodes:
                mv = nodes[0].get("manufacturer", b"")
                mp = nodes[0].get("product-name", b"")
                if isinstance(mv, bytes):
                    board_vendor = mv.rstrip(b"\x00").decode("utf-8", errors="replace")
                if isinstance(mp, bytes):
                    board_product = mp.rstrip(b"\x00").decode("utf-8", errors="replace")
        except Exception:
            pass

    profile = lookup_hw_profile(vendor_id, device_id, rev_id=rev_id) if vendor_id else None
    is_apu = profile["is_apu"] if profile else True
    if vram_bytes == 0:
        vram_bytes = 512 * MIB if is_apu else 8 * GIB

    vram_plan = compute_vram_plan(is_apu, vram_bytes, bar0_bytes, ram_bytes)
    quirk = match_machine_quirk(
        board_vendor=board_vendor,
        board_product=board_product,
        subsys_vendor=subsys_vendor,
        subsys_device=subsys_device,
        edid_vendor=edid_vendor,
        edid_product=edid_product,
        edid_width_mm=edid_w_mm,
        edid_height_mm=edid_h_mm,
    )

    boot_args = _read_boot_args()
    boot_args_sha256 = hashlib.sha256(boot_args.encode("utf-8")).hexdigest() if boot_args else None

    return {
        "mode": "detect",
        "detected": {
            "cpu_brand": cpu_brand,
            "system_ram_gib": round(ram_bytes / GIB, 2) if ram_bytes else 0,
            "pci_vendor_id": f"0x{vendor_id:04x}" if vendor_id else None,
            "pci_device_id": f"0x{device_id:04x}" if device_id else None,
            "pci_rev_id": f"0x{rev_id:02x}" if rev_id is not None else None,
            "pci_subsys_vendor": f"0x{subsys_vendor:04x}" if subsys_vendor else None,
            "pci_subsys_device": f"0x{subsys_device:04x}" if subsys_device else None,
            "edid_vendor_id": f"0x{edid_vendor:04x}" if edid_vendor else None,
            "edid_product_id": f"0x{edid_product:04x}" if edid_product else None,
            "edid_panel_mm": {"width_mm": edid_w_mm, "height_mm": edid_h_mm},
            "boot_args_present": bool(boot_args),
            "boot_args_has_phxdebug": ("phxdebug=1" in boot_args.split()) if boot_args else False,
            "boot_args_sha256": boot_args_sha256,
        },
        "hw_profile": profile,
        "vram_policy": vram_plan,
        "machine_quirk": quirk,
    }


def build_startup_config(boot_args_sha256: Optional[str] = None,
                         install_root: str = DEFAULT_INSTALL_ROOT,
                         desktop: str = "auto",
                         prepared_boot: str = "probe-generated") -> Dict[str, Any]:
    """Emit a tools/phx_v2_startup.py-compatible startup-config.json (expect_build: 36)."""
    root = os.path.normpath(install_root)
    if not os.path.isabs(root) or root == "/":
        raise ValueError("install_root must be a normalized non-root absolute path")
    if desktop not in ("auto", "m2"):
        raise ValueError("desktop must be 'auto' or 'm2'")

    sealed: Optional[Dict[str, str]] = None
    if boot_args_sha256:
        sealed = {
            "boot_args_sha256": boot_args_sha256,
            "prepared_boot": prepared_boot,
        }

    return {
        "version": 2,
        "install_root": root,
        "expect_build": REQUIRED_KEXT_BUILD,
        "hidpi": "auto",
        "sealed_contract": sealed,
        "claim": True,
        "in_kernel_boot": False,
        "desktop": desktop,
        "journal": "/var/db/phx-v2-startup",
        "mesboot": f"{root}/gpu/phxctl/mesboot",
        "phxctl": f"{root}/gpu/phxctl/phxctl",
        "full_sh": f"{root}/gpu/full.sh",
        "phxboot_off": DEFAULT_PHXBOOT_OFF,
        "commands": {
            "sysctl": "/usr/sbin/sysctl",
            "ioreg": "/usr/sbin/ioreg",
            "nvram": "/usr/sbin/nvram",
            "stat": "/usr/bin/stat",
            "bash": "/bin/bash",
            "pgrep": "/usr/bin/pgrep",
        },
        "poll_s": 0.25,
        "timeouts": {
            "service_s": 60.0,
            "sysctl_s": 10.0,
            "bringup_s": 300.0,
            "pm_s": 90.0,
            "claim_s": 20.0,
        },
        "m2": {
            "presence_s": 60.0,
            "hold_budget_s": 90.0,
            "arm_wait_s": 8.0,
            "panel_wait_s": 20.0,
            "settle_s": 30.0,
            "allow_file": "/Library/GPUBundles/nvmtl-allow.txt",
        },
    }


def _parse_hex_or_int(value: str) -> int:
    return int(value, 0)


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="NullArc read-only hardware probe and dynamic startup-config generator."
    )
    mode_grp = parser.add_mutually_exclusive_group(required=True)
    mode_grp.add_argument("--detect", action="store_true",
                          help="Read-only probe current macOS host via ioreg/sysctl.")
    mode_grp.add_argument("--simulate", action="store_true",
                          help="Simulate a target GPU/VRAM/RAM configuration offline.")
    mode_grp.add_argument("--emit-startup-config", action="store_true",
                          help="Generate a v2 startup-config.json (expect_build=36).")

    parser.add_argument("--vendor-id", type=_parse_hex_or_int, default=PCI_VENDOR_AMD,
                        help="PCI vendor ID (default: 0x1002).")
    parser.add_argument("--pci-id", type=_parse_hex_or_int, default=0x15BF,
                        help="PCI device ID for --simulate (e.g. 0x15bf, 0x1900, 0x747e).")
    parser.add_argument("--rev-id", type=_parse_hex_or_int, default=None,
                        help="Optional PCI revision ID (e.g. 0xca).")
    parser.add_argument("--cu-count", type=int, default=None,
                        help="Optional discovered active CU count for sub-SKU refinement.")
    parser.add_argument("--vram-mib", type=int, default=4096,
                        help="Total VRAM / BIOS UMA carveout size in MiB (default: 4096).")
    parser.add_argument("--bar0-mib", type=int, default=None,
                        help="Optional PCIe BAR0 aperture size in MiB (default: auto).")
    parser.add_argument("--ram-gib", type=int, default=32,
                        help="Total system RAM in GiB (default: 32).")
    parser.add_argument("--board-vendor", type=str, default="",
                        help="Optional board vendor string for quirk matching.")
    parser.add_argument("--board-product", type=str, default="",
                        help="Optional board product string for quirk matching.")
    parser.add_argument("--subsys-vendor", type=_parse_hex_or_int, default=0,
                        help="Optional PCI subsystem vendor ID (e.g. 0x17aa).")
    parser.add_argument("--subsys-device", type=_parse_hex_or_int, default=0,
                        help="Optional PCI subsystem device ID (e.g. 0x3801).")
    parser.add_argument("--edid-vendor", type=_parse_hex_or_int, default=0,
                        help="Optional EDID vendor ID (e.g. 0x0e6f).")
    parser.add_argument("--edid-product", type=_parse_hex_or_int, default=0,
                        help="Optional EDID product ID (e.g. 0x1615).")
    parser.add_argument("--edid-mm", type=str, default="0x0",
                        help="Optional EDID physical dimensions WxH in mm (e.g. 344x215).")

    parser.add_argument("--desktop", choices=("auto", "m2"), default="auto",
                        help="Startup desktop mode for --emit-startup-config (default: auto).")
    parser.add_argument("--boot-args", type=str, default=None,
                        help="Explicit boot-args string to hash (otherwise reads live nvram).")
    parser.add_argument("--dry-run", action="store_true",
                        help="Print startup-config JSON to stdout without writing any file.")
    parser.add_argument("--out", type=str, default=None,
                        help="Output path for --emit-startup-config (refuses live startup dir).")

    args = parser.parse_args(argv)

    if args.detect:
        result = detect_host()
        print(json.dumps(result, indent=2, sort_keys=False))
        return 0

    if args.simulate:
        try:
            w_str, h_str = args.edid_mm.lower().split("x", 1)
            edid_w, edid_h = int(w_str), int(h_str)
        except ValueError:
            parser.error("--edid-mm must be formatted as WxH (e.g. 344x215)")

        profile = lookup_hw_profile(args.vendor_id, args.pci_id,
                                    rev_id=args.rev_id, cu_count=args.cu_count)
        if profile is None:
            out = {
                "mode": "simulate",
                "status": "UNSUPPORTED_PCI_ID",
                "vendor_id": f"0x{args.vendor_id:04x}",
                "device_id": f"0x{args.pci_id:04x}",
                "hw_profile": None,
                "vram_policy": None,
                "machine_quirk": None,
            }
            print(json.dumps(out, indent=2))
            return 2

        vram_bytes = args.vram_mib * MIB
        bar0_bytes = args.bar0_mib * MIB if args.bar0_mib is not None else None
        ram_bytes = args.ram_gib * GIB
        vram_plan = compute_vram_plan(profile["is_apu"], vram_bytes, bar0_bytes, ram_bytes)
        quirk = match_machine_quirk(
            board_vendor=args.board_vendor,
            board_product=args.board_product,
            subsys_vendor=args.subsys_vendor,
            subsys_device=args.subsys_device,
            edid_vendor=args.edid_vendor,
            edid_product=args.edid_product,
            edid_width_mm=edid_w,
            edid_height_mm=edid_h,
        )
        out = {
            "mode": "simulate",
            "hw_profile": profile,
            "vram_policy": vram_plan,
            "machine_quirk": quirk,
        }
        print(json.dumps(out, indent=2))
        return 0 if vram_plan["status"] == "OK" else 1

    # --emit-startup-config
    if args.boot_args is not None:
        ba_str = args.boot_args
    else:
        ba_str = _read_boot_args()
    ba_digest = hashlib.sha256(ba_str.encode("utf-8")).hexdigest() if ba_str else None
    cfg = build_startup_config(boot_args_sha256=ba_digest, desktop=args.desktop)
    text = json.dumps(cfg, indent=2) + "\n"

    if args.out and not args.dry_run:
        out_path = Path(args.out).resolve()
        live_dir = Path("/Users/Shared/phx-v2/startup").resolve()
        if out_path == live_dir or live_dir in out_path.parents:
            sys.stderr.write(
                f"REFUSED: {out_path} lies inside live startup directory {live_dir}; "
                "use a staging path or --dry-run.\n"
            )
            return 3
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(text, encoding="utf-8")
        print(f"Wrote startup config (expect_build={cfg['expect_build']}) to {out_path}")
    else:
        sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
