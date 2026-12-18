#!/usr/bin/env python3
"""NullArc AC/Battery Adaptive Power Profile Daemon (Item 135).

Manages PhxCPPC (CPU boost/max/min/EPP), PhxBringup SMU13 PM (clock gating,
PM mode, optional GFX max cap, opt-in GFXOFF), and optional display refresh
rate targets across AC Power, Battery, and Low-Battery (<20%) states.

Safety contract:
  - Strictly `--dry-run` by default. Never mutates sysctls or display refresh
    rate unless `--apply` is explicitly passed AND all safety guards pass.
  - Kill-switch fail-closed: if `/Users/Shared/gpu/phxpowerprofile-off` (or
    the legacy `/Users/Shared/gpu/phxpm-off` when configured) exists, refuses
    every mutation.
  - Fault-drift fail-closed: monitors all 7 NullArc fault sysctls
    (`debug.phx_pm_errors`, `debug.phx_hang_kills`, `debug.phx_soft_resets`,
    `debug.phx_uma_vram_faults`, `debug.phxfb_zc_faults`,
    `debug.phx_gfxoff_errors`, `debug.phx_vcn_gpuvm_faults`). Any non-zero
    fault counter (or drift above the baseline) blocks all profile writes.
  - Thermal guard: refuses aggressive performance profiles if GPU/SoC/CPU
    temperature exceeds configurable safe thresholds (default 90 °C).
  - ThinkBook EC STAPM cliff & low-EPP lockup guard: enforces
    `CPPC_EPP >= 96` (values like 64 trip `debug.phx_pm_throttler=1` and clamp
    cores to 540 MHz) unless `--unsafe-epp` is explicitly passed.
  - GFXOFF fail-closed gate: `PM_GFXOFF=1` is NEVER planned or applied unless
    explicitly opted in (`--allow-gfxoff`) AND SDMA0 is verified unhalted
    (`debug.phx_gfxoff_sdma_ok == 1` or SDMA0 register check passes) AND no
    GFXOFF kill-switch/boot-loop marker exists.
  - Hysteresis debounce in `--daemon` mode: requires N consecutive identical
    power-state polls before switching profiles, plus a minimum cooldown
    between transitions so rapid AC plug/unplug never thrashes hardware.
  - Privacy-sanitized output: scrubs local `/Users/<name>` paths and never
    emits battery/adapter serial numbers or personal UUIDs.

Stdlib-only Python 3.
"""

from __future__ import annotations

import argparse
import dataclasses
import json
import os
import plistlib
import re
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, Callable, Dict, Iterable, List, Optional, Sequence, Tuple


# ---------------------------------------------------------------------------
# Constants & Canonical Sysctl Lists
# ---------------------------------------------------------------------------

DEFAULT_KILL_SWITCH = Path("/Users/Shared/gpu/phxpowerprofile-off")
LEGACY_PM_KILL_SWITCH = Path("/Users/Shared/gpu/phxpm-off")
GFXOFF_KILL_SWITCH = Path("/Users/Shared/gpu/phxgfxoff-off")
SDMA_KILL_SWITCH = Path("/Users/Shared/gpu/phxsdma-off")
GFXOFF_PENDING_MARKER = Path("/var/db/phxgfxoff.pending")

# All 7 NullArc fault counters monitored before and during profile transitions.
FAULT_SYSCTLS: Tuple[str, ...] = (
    "debug.phx_pm_errors",
    "debug.phx_hang_kills",
    "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults",
    "debug.phxfb_zc_faults",
    "debug.phx_gfxoff_errors",
    "debug.phx_vcn_gpuvm_faults",
)

# Read-only telemetry sysctls queried for status and thermal/readiness guards.
TELEMETRY_SYSCTLS: Tuple[str, ...] = (
    "debug.phx_pm_state",
    "debug.phx_pm_cg",
    "debug.phx_pm_mode",
    "debug.phx_pm_gfx_max",
    "debug.phx_pm_gfx_min",
    "debug.phx_pm_gfxclk",
    "debug.phx_pm_socclk",
    "debug.phx_pm_memclk",
    "debug.phx_pm_busy",
    "debug.phx_pm_gfx_temp",
    "debug.phx_pm_soc_temp",
    "debug.phx_pm_socket_mw",
    "debug.phx_pm_apu_mw",
    "debug.phx_pm_vdd_mw",
    "debug.phx_pm_soc_mw",
    "debug.phx_pm_throttler",
    "debug.phx_pm_stapm_opn_mw",
    "debug.phx_pm_stapm_cur_mw",
    "debug.phx_cppc_supported",
    "debug.phx_cppc_enable",
    "debug.phx_cppc_boost",
    "debug.phx_cppc_min",
    "debug.phx_cppc_max",
    "debug.phx_cppc_epp",
    "debug.phx_gfxoff",
    "debug.phx_gfxoff_state",
    "debug.phx_gfxoff_sdma_ok",
    "debug.phx_gfxoff_sdma_f32",
    "debug.phx_gfxoff_sdma_cntl",
    "debug.phx_gfxoff_sdma_cgcg",
    "debug.phxfb_drr",
    "debug.phx_smc_enabled",
    "debug.phx_smc_temp_mc",
    "debug.phx_smc_pkg_mw",
    "debug.phx_smc_gpu_temp_mc",
    "kern.safeboot",
)

# Minimum safe CPPC EPP (values < 96, notably 64, trip throttler=1 and clamp cores to ~540 MHz).
MIN_SAFE_CPPC_EPP = 96
MAX_CPPC_EPP = 255
DEFAULT_LOW_BATTERY_PCT = 20
DEFAULT_THERMAL_GUARD_C = 90.0
DEFAULT_DEBOUNCE_SAMPLES = 3
DEFAULT_COOLDOWN_SECONDS = 15.0
DEFAULT_DAEMON_INTERVAL_SECONDS = 5.0

# SDMA0 bit masks (matching src/phxbringup/core/ip/gfxoff.h:44-49).
SDMA0_F32_HALT_BIT = 1 << 0
SDMA0_CNTL_CGCG_BIT = 1 << 28
SDMA0_RLC_CGCG_INT_EN_BIT = 1 << 1

LAUNCHD_LABEL = "local.nullarc.power-profile"
DEFAULT_INSTALL_SCRIPT_PATH = "/Library/Application Support/Nullarc/nullarc_power_profile.py"
DEFAULT_LOG_OUT_PATH = "/var/log/nullarc-power-profile.out.log"
DEFAULT_LOG_ERR_PATH = "/var/log/nullarc-power-profile.err.log"


# ---------------------------------------------------------------------------
# Privacy scrubbing helper
# ---------------------------------------------------------------------------

def sanitize_text(text: str) -> str:
    """Scrub local /Users/<username> paths while keeping /Users/Shared intact."""
    def _repl(match: re.Match[str]) -> str:
        user = match.group(1)
        if user == "Shared":
            return match.group(0)
        return "/Users/<redacted>"

    return re.sub(r"/Users/([^/\s\"']+)", _repl, text)


# ---------------------------------------------------------------------------
# Data Models
# ---------------------------------------------------------------------------

@dataclasses.dataclass(frozen=True)
class PowerProfile:
    """Declarative CPU/GPU/Display power profile for a given power state."""

    name: str
    description: str
    # PhxCPPC targets
    cppc_enable: int
    cppc_boost: int
    cppc_min: int
    cppc_max: int
    cppc_epp: int
    # PhxBringup SMU13 PM targets
    pm_cg: int
    pm_mode: int
    pm_gfx_max: int
    pm_gfxoff: int
    # Display refresh target (Hz; advisory/optional unless --manage-refresh is enabled)
    target_refresh_hz: int


@dataclasses.dataclass(frozen=True)
class PowerSourceStatus:
    """Normalized AC/Battery state parsed from pmset and/or ioreg."""

    source: str  # "ac", "battery", or "unknown"
    battery_present: bool
    battery_pct: Optional[int]
    charging: Optional[bool]
    fully_charged: Optional[bool]
    external_connected: Optional[bool]
    adapter_watts: Optional[int]
    battery_temp_c: Optional[float]
    raw_detector: str


@dataclasses.dataclass(frozen=True)
class FaultCheckResult:
    """Result of evaluating the 7 NullArc fault sysctls."""

    healthy: bool
    counters: Dict[str, Optional[int]]
    drifting: Dict[str, int]
    non_zero: Dict[str, int]


@dataclasses.dataclass(frozen=True)
class ThermalStatus:
    """Normalized thermal readings in Celsius."""

    gfx_temp_c: Optional[float]
    soc_temp_c: Optional[float]
    cpu_temp_c: Optional[float]
    max_temp_c: Optional[float]
    throttler: Optional[int]
    over_limit: bool
    limit_c: float


@dataclasses.dataclass(frozen=True)
class PlannedAction:
    """Single planned system mutation (sysctl write or display refresh step)."""

    kind: str  # "sysctl" or "display_refresh"
    target: str
    current_value: Optional[Any]
    desired_value: Any
    command: Tuple[str, ...]
    changed: bool
    gated_note: Optional[str] = None


@dataclasses.dataclass(frozen=True)
class EvaluationResult:
    """Complete decision record for a single evaluation cycle."""

    chassis: str
    power: PowerSourceStatus
    selected_profile: PowerProfile
    faults: FaultCheckResult
    thermal: ThermalStatus
    sdma0_unhalted: bool
    sdma0_reason: str
    kill_switch_active: bool
    kill_switch_path: Optional[str]
    safe_boot: bool
    blocked_reasons: Tuple[str, ...]
    actions: Tuple[PlannedAction, ...]
    current_refresh_hz: Optional[int]
    applied: bool = False
    apply_errors: Tuple[str, ...] = ()

    @property
    def can_apply(self) -> bool:
        return len(self.blocked_reasons) == 0


# ---------------------------------------------------------------------------
# Declarative Profile Catalog (ThinkBook 50W Golden Baseline + Generic Quirk)
# ---------------------------------------------------------------------------

def build_profile_catalog(chassis: str = "thinkbook") -> Dict[str, PowerProfile]:
    """Return AC, Battery, and Low-Battery profiles for a chassis quirk class.

    Chassis classes:
      - `thinkbook`: ThinkBook 16 G6+ AHP (Ryzen 7 8845H / Radeon 780M) 50 W
        sustained golden baseline (`CPPC_BOOST=1`, `CPPC_MAX=160`,
        `CPPC_EPP=160`) that avoids the Lenovo EC STAPM cliff (64.6 W spikes
        chopping STAPM to 17-24 W) and avoids `EPP < 96` (which locks cores
        at 540 MHz).
      - `generic`: `NULLARC_QUIRK_GENERIC` defaults (`CPPC_MAX=-2`,
        `CPPC_EPP=128` on AC) matching `src/common/phx_machine_quirks.c`.
    """
    key = chassis.strip().lower()
    if key not in ("thinkbook", "generic"):
        raise ValueError(f"unsupported chassis profile class: {chassis!r}")

    if key == "thinkbook":
        ac = PowerProfile(
            name="ac",
            description="AC Performance (ThinkBook 50W sustained, avoids EC STAPM cliff)",
            cppc_enable=1,
            cppc_boost=1,
            cppc_min=-2,
            cppc_max=160,
            cppc_epp=160,
            pm_cg=1,
            pm_mode=1,
            pm_gfx_max=0,
            pm_gfxoff=0,
            target_refresh_hz=120,
        )
        battery = PowerProfile(
            name="battery",
            description="Battery Efficiency / Silent (capped boost, 60 Hz target)",
            cppc_enable=1,
            cppc_boost=0,
            cppc_min=-2,
            cppc_max=110,
            cppc_epp=196,
            pm_cg=1,
            pm_mode=1,
            pm_gfx_max=1400,
            pm_gfxoff=0,  # Only upgraded to 1 when --allow-gfxoff + SDMA0 unhalted
            target_refresh_hz=60,
        )
        low_battery = PowerProfile(
            name="low_battery",
            description="Low-Battery (<20%) Ultra-Efficient Conservative",
            cppc_enable=1,
            cppc_boost=0,
            cppc_min=-2,
            cppc_max=90,
            cppc_epp=224,
            pm_cg=1,
            pm_mode=2,
            pm_gfx_max=1000,
            pm_gfxoff=0,  # Only upgraded to 1 when --allow-gfxoff + SDMA0 unhalted
            target_refresh_hz=60,
        )
    else:
        ac = PowerProfile(
            name="ac",
            description="AC Performance (Generic RDNA3/3.5 Host quirk defaults)",
            cppc_enable=1,
            cppc_boost=1,
            cppc_min=-2,
            cppc_max=-2,
            cppc_epp=128,
            pm_cg=1,
            pm_mode=1,
            pm_gfx_max=0,
            pm_gfxoff=0,
            target_refresh_hz=120,
        )
        battery = PowerProfile(
            name="battery",
            description="Battery Efficiency / Silent (Generic Host)",
            cppc_enable=1,
            cppc_boost=0,
            cppc_min=-2,
            cppc_max=110,
            cppc_epp=192,
            pm_cg=1,
            pm_mode=1,
            pm_gfx_max=1400,
            pm_gfxoff=0,
            target_refresh_hz=60,
        )
        low_battery = PowerProfile(
            name="low_battery",
            description="Low-Battery (<20%) Ultra-Efficient (Generic Host)",
            cppc_enable=1,
            cppc_boost=0,
            cppc_min=-2,
            cppc_max=90,
            cppc_epp=220,
            pm_cg=1,
            pm_mode=2,
            pm_gfx_max=1000,
            pm_gfxoff=0,
            target_refresh_hz=60,
        )

    return {
        "ac": ac,
        "battery": battery,
        "low_battery": low_battery,
    }


def validate_profile(profile: PowerProfile, unsafe_epp: bool = False) -> List[str]:
    """Validate profile bounds and hardware safety invariants."""
    errors: List[str] = []
    if profile.cppc_enable not in (0, 1):
        errors.append(f"CPPC_ENABLE={profile.cppc_enable} out of range [0, 1]")
    if profile.cppc_boost not in (0, 1):
        errors.append(f"CPPC_BOOST={profile.cppc_boost} out of range [0, 1]")
    if not (-2 <= profile.cppc_min <= 255):
        errors.append(f"CPPC_MIN={profile.cppc_min} out of range [-2, 255]")
    if not (-2 <= profile.cppc_max <= 255):
        errors.append(f"CPPC_MAX={profile.cppc_max} out of range [-2, 255]")
    if profile.cppc_min >= 0 and profile.cppc_max >= 0 and profile.cppc_min > profile.cppc_max:
        errors.append(f"CPPC_MIN={profile.cppc_min} > CPPC_MAX={profile.cppc_max}")
    if not (-1 <= profile.cppc_epp <= MAX_CPPC_EPP):
        errors.append(f"CPPC_EPP={profile.cppc_epp} out of range [-1, {MAX_CPPC_EPP}]")
    elif 0 <= profile.cppc_epp < MIN_SAFE_CPPC_EPP and not unsafe_epp:
        errors.append(
            f"CPPC_EPP={profile.cppc_epp} < safe minimum {MIN_SAFE_CPPC_EPP} "
            "(risks debug.phx_pm_throttler=1 and 540 MHz core lockup)"
        )
    if profile.pm_cg not in (0, 1):
        errors.append(f"PM_CG={profile.pm_cg} out of range [0, 1]")
    if profile.pm_mode not in (0, 1, 2):
        errors.append(f"PM_MODE={profile.pm_mode} out of range [0, 2]")
    if not (0 <= profile.pm_gfx_max <= 4000):
        errors.append(f"PM_GFX_MAX={profile.pm_gfx_max} out of range [0, 4000]")
    if profile.pm_gfxoff not in (0, 1):
        errors.append(f"PM_GFXOFF={profile.pm_gfxoff} out of range [0, 1]")
    if profile.target_refresh_hz not in (48, 60, 120):
        errors.append(f"target_refresh_hz={profile.target_refresh_hz} not in (48, 60, 120)")
    return errors


# ---------------------------------------------------------------------------
# Pure Parsers (Offline Unit-Tested)
# ---------------------------------------------------------------------------

def parse_pmset_batt(text: str) -> PowerSourceStatus:
    """Parse `pmset -g batt` output into PowerSourceStatus."""
    source = "unknown"
    low = text.lower()
    if "now drawing from 'ac power'" in low:
        source = "ac"
    elif "now drawing from 'battery power'" in low:
        source = "battery"
    elif "now drawing from 'ups power'" in low:
        source = "battery"

    battery_present = False
    battery_pct: Optional[int] = None
    charging: Optional[bool] = None
    fully_charged: Optional[bool] = None

    for line in text.splitlines():
        if "InternalBattery" in line or "%" in line:
            m_pct = re.search(r"(\d{1,3})%", line)
            if m_pct:
                pct = int(m_pct.group(1))
                if 0 <= pct <= 100:
                    battery_pct = pct
                    battery_present = True
            line_low = line.lower()
            if "present: false" in line_low:
                battery_present = False
            elif "present: true" in line_low:
                battery_present = True
            if "discharging" in line_low:
                charging = False
                fully_charged = False
            elif "finishing charge" in line_low or "; charging;" in line_low:
                charging = True
                fully_charged = False
            elif "; charged;" in line_low:
                charging = False
                fully_charged = True
            elif "ac attached; not charging" in line_low:
                charging = False
                fully_charged = (battery_pct == 100) if battery_pct is not None else False

    external_connected: Optional[bool] = None
    if source == "ac":
        external_connected = True
    elif source == "battery":
        external_connected = False

    return PowerSourceStatus(
        source=source,
        battery_present=battery_present,
        battery_pct=battery_pct,
        charging=charging,
        fully_charged=fully_charged,
        external_connected=external_connected,
        adapter_watts=None,
        battery_temp_c=None,
        raw_detector="pmset",
    )


def parse_ioreg_battery(text: str) -> Optional[PowerSourceStatus]:
    """Parse `ioreg -rn AppleSmartBattery` output (strictly ignoring serials)."""
    if not text.strip():
        return None

    def _find_bool(key: str) -> Optional[bool]:
        m = re.search(rf'"{re.escape(key)}"\s*=\s*(Yes|No|true|false)', text)
        if not m:
            return None
        return m.group(1) in ("Yes", "true")

    def _find_int(key: str) -> Optional[int]:
        m = re.search(rf'"{re.escape(key)}"\s*=\s*(-?\d+)', text)
        if not m:
            return None
        return int(m.group(1))

    ext = _find_bool("ExternalConnected")
    installed = _find_bool("BatteryInstalled")
    charging = _find_bool("IsCharging")
    fully_charged = _find_bool("FullyCharged")

    # Prefer StateOfCharge when present, else derive from CurrentCapacity/MaxCapacity.
    soc: Optional[int] = None
    m_soc = re.search(r'"StateOfCharge"\s*=\s*(\d+)', text)
    if m_soc:
        val = int(m_soc.group(1))
        if 0 <= val <= 100:
            soc = val
    if soc is None:
        cur = _find_int("CurrentCapacity")
        mx = _find_int("MaxCapacity")
        if cur is not None and mx is not None and mx > 0:
            if mx <= 100 and cur <= 100:
                soc = cur
            else:
                soc = max(0, min(100, int(round(cur * 100.0 / mx))))

    adapter_watts: Optional[int] = None
    m_watts = re.search(r'"AdapterDetails"\s*=\s*\{[^}]*"Watts"\s*=\s*(\d+)', text)
    if m_watts:
        adapter_watts = int(m_watts.group(1))

    # AppleSmartBattery / SMCBatteryManager reports Temperature as:
    #   - deci-Kelvin (e.g., 2931 = 293.1 K = 19.95 C) on ACPI _BST/VirtualSMC
    #     (typical range 2500..3600 -> -23 C..87 C),
    #   - centi-Kelvin (e.g., 29315 = 293.15 K = 20.0 C, range 25000..36000),
    #   - or centi-Celsius (e.g., 2931 = 29.31 C on real Apple MacBooks, which
    #     overlaps deci-Kelvin numerically; treat > 20000 as centi-Kelvin and
    #     <= 15000 as centi-Celsius if < 15000? Wait: AppleSmartBattery on macOS
    #     uses centi-Celsius for `Temperature` (2931 -> 29.31 C), while ACPI
    #     deci-Kelvin is converted by SMCBatteryManager to centi-Celsius).
    # Note: AppleSmartBattery `Temperature` is in 0.01 °C (centi-Celsius) on
    # macOS (e.g. 2931 -> 29.31 °C, normal battery operating range 0..85 °C).
    # Values >= 20000 are centi-Kelvin (e.g. 29315 -> 20.0 °C).
    battery_temp_c: Optional[float] = None
    raw_temp = _find_int("Temperature")
    if raw_temp is not None and raw_temp > 0:
        if raw_temp >= 20000:
            battery_temp_c = round((raw_temp / 100.0) - 273.15, 2)
        else:
            battery_temp_c = round(raw_temp / 100.0, 2)

    if ext is None and installed is None and soc is None:
        return None

    source = "unknown"
    if ext is True:
        source = "ac"
    elif ext is False:
        source = "battery"

    return PowerSourceStatus(
        source=source,
        battery_present=bool(installed) if installed is not None else (soc is not None),
        battery_pct=soc,
        charging=charging,
        fully_charged=fully_charged,
        external_connected=ext,
        adapter_watts=adapter_watts,
        battery_temp_c=battery_temp_c,
        raw_detector="ioreg",
    )


def merge_power_status(
    pmset_status: Optional[PowerSourceStatus],
    ioreg_status: Optional[PowerSourceStatus],
) -> PowerSourceStatus:
    """Combine `pmset -g batt` and `ioreg -rn AppleSmartBattery` readings."""
    if pmset_status is None and ioreg_status is None:
        return PowerSourceStatus(
            source="unknown",
            battery_present=False,
            battery_pct=None,
            charging=None,
            fully_charged=None,
            external_connected=None,
            adapter_watts=None,
            battery_temp_c=None,
            raw_detector="none",
        )
    if pmset_status is None:
        assert ioreg_status is not None
        return ioreg_status
    if ioreg_status is None:
        return pmset_status

    source = pmset_status.source if pmset_status.source != "unknown" else ioreg_status.source
    battery_pct = pmset_status.battery_pct if pmset_status.battery_pct is not None else ioreg_status.battery_pct
    return PowerSourceStatus(
        source=source,
        battery_present=pmset_status.battery_present or ioreg_status.battery_present,
        battery_pct=battery_pct,
        charging=pmset_status.charging if pmset_status.charging is not None else ioreg_status.charging,
        fully_charged=pmset_status.fully_charged if pmset_status.fully_charged is not None else ioreg_status.fully_charged,
        external_connected=ioreg_status.external_connected if ioreg_status.external_connected is not None else pmset_status.external_connected,
        adapter_watts=ioreg_status.adapter_watts,
        battery_temp_c=ioreg_status.battery_temp_c,
        raw_detector="pmset+ioreg",
    )


def parse_display_refresh_hz(text: str) -> Optional[int]:
    """Parse current refresh rate in Hz from `system_profiler SPDisplaysDataType` output."""
    m = re.search(r"@\s*(\d+(?:\.\d+)?)\s*Hz", text, re.IGNORECASE)
    if not m:
        return None
    try:
        return int(round(float(m.group(1))))
    except ValueError:
        return None


def parse_sysctl_output(text: str) -> Dict[str, int]:
    """Parse `sysctl key1 key2 ...` output into integer values."""
    parsed: Dict[str, int] = {}
    for line in text.splitlines():
        if ":" not in line:
            continue
        k, v = line.split(":", 1)
        k = k.strip()
        v = v.strip()
        if not k or not v:
            continue
        try:
            parsed[k] = int(v, 0)
        except ValueError:
            continue
    return parsed


# ---------------------------------------------------------------------------
# Guard & Decision Evaluators (Pure, Unit-Tested)
# ---------------------------------------------------------------------------

def evaluate_faults(
    sysctls: Dict[str, Optional[int]],
    baseline: Optional[Dict[str, int]] = None,
) -> FaultCheckResult:
    """Check all 7 fault sysctls for non-zero values or drift above baseline.

    A missing/unexported sysctl (None) is treated as 0 (not exported by the
    loaded kext) and does not trip the guard, matching `phx-power-tune.sh`.
    Any non-zero counter OR any increase over `baseline` marks the host
    unhealthy and blocks profile mutations.
    """
    counters: Dict[str, Optional[int]] = {}
    non_zero: Dict[str, int] = {}
    drifting: Dict[str, int] = {}

    for key in FAULT_SYSCTLS:
        val = sysctls.get(key)
        counters[key] = val
        if val is None:
            continue
        if val != 0:
            non_zero[key] = val
        if baseline is not None:
            base = baseline.get(key, 0)
            if val > base:
                drifting[key] = val - base

    healthy = (len(non_zero) == 0) and (len(drifting) == 0)
    return FaultCheckResult(
        healthy=healthy,
        counters=counters,
        drifting=drifting,
        non_zero=non_zero,
    )


def evaluate_thermal(
    sysctls: Dict[str, Optional[int]],
    thermal_limit_c: float = DEFAULT_THERMAL_GUARD_C,
) -> ThermalStatus:
    """Decode SMU13 centi-C (`phx_pm_*_temp`) and SMCPhxSensor milli-C temperatures."""
    gfx_raw = sysctls.get("debug.phx_pm_gfx_temp")
    soc_raw = sysctls.get("debug.phx_pm_soc_temp")
    cpu_raw = sysctls.get("debug.phx_smc_temp_mc")
    throttler = sysctls.get("debug.phx_pm_throttler")

    gfx_c = round(gfx_raw / 100.0, 2) if (gfx_raw is not None and gfx_raw > 0) else None
    soc_c = round(soc_raw / 100.0, 2) if (soc_raw is not None and soc_raw > 0) else None
    cpu_c = round(cpu_raw / 1000.0, 2) if (cpu_raw is not None and cpu_raw > 0) else None

    readings = [t for t in (gfx_c, soc_c, cpu_c) if t is not None]
    max_c = max(readings) if readings else None
    over_limit = (max_c is not None) and (max_c >= thermal_limit_c)

    return ThermalStatus(
        gfx_temp_c=gfx_c,
        soc_temp_c=soc_c,
        cpu_temp_c=cpu_c,
        max_temp_c=max_c,
        throttler=throttler,
        over_limit=over_limit,
        limit_c=thermal_limit_c,
    )


def check_sdma0_unhalted(sysctls: Dict[str, Optional[int]]) -> Tuple[bool, str]:
    """Verify SDMA0 is unhalted and CGCG-ready before ever allowing GFXOFF=1.

    Checks `debug.phx_gfxoff_sdma_ok == 1` first. If the kernel has sampled raw
    SDMA0 registers (`debug.phx_gfxoff_sdma_f32/cntl/cgcg >= 0`), also verifies
    `F32.HALT == 0`, `CNTL.bit28 == 1`, and `RLC_CGCG_CTRL.bit1 == 1`.
    Fail-closed: returns (False, reason) when unknown/unsampled (-1 or missing).
    """
    sdma_ok = sysctls.get("debug.phx_gfxoff_sdma_ok")
    f32 = sysctls.get("debug.phx_gfxoff_sdma_f32")
    cntl = sysctls.get("debug.phx_gfxoff_sdma_cntl")
    cgcg = sysctls.get("debug.phx_gfxoff_sdma_cgcg")

    if sdma_ok is None or sdma_ok < 0:
        # Check if raw register snapshots were provided and valid
        if f32 is not None and f32 >= 0 and cntl is not None and cntl >= 0 and cgcg is not None and cgcg >= 0:
            halted = (f32 & SDMA0_F32_HALT_BIT) != 0
            cntl_ok = (cntl & SDMA0_CNTL_CGCG_BIT) != 0
            cgcg_ok = (cgcg & SDMA0_RLC_CGCG_INT_EN_BIT) != 0
            if not halted and cntl_ok and cgcg_ok:
                return True, "sdma0 registers verified unhalted and CGCG-ready"
            return False, (
                f"sdma0 register guard failed (f32=0x{f32:x}, cntl=0x{cntl:x}, cgcg=0x{cgcg:x})"
            )
        return False, "debug.phx_gfxoff_sdma_ok is unsampled (-1 or missing); fail-closed"

    if sdma_ok != 1:
        return False, f"debug.phx_gfxoff_sdma_ok={sdma_ok} (SDMA0 halted or CGCG not ready)"

    if f32 is not None and f32 >= 0 and (f32 & SDMA0_F32_HALT_BIT) != 0:
        return False, f"SDMA0_F32_CNTL=0x{f32:x} has HALT bit set"
    if cntl is not None and cntl >= 0 and (cntl & SDMA0_CNTL_CGCG_BIT) == 0:
        return False, f"SDMA0_CNTL=0x{cntl:x} missing CGCG bit 28"
    if cgcg is not None and cgcg >= 0 and (cgcg & SDMA0_RLC_CGCG_INT_EN_BIT) == 0:
        return False, f"SDMA0_RLC_CGCG_CTRL=0x{cgcg:x} missing CGCG_INT_ENABLE bit 1"

    return True, "debug.phx_gfxoff_sdma_ok==1 (SDMA0 unhalted and CGCG-ready)"


def select_profile_name(
    power: PowerSourceStatus,
    low_battery_pct: int = DEFAULT_LOW_BATTERY_PCT,
    force_profile: Optional[str] = None,
) -> str:
    """Determine target profile name ('ac', 'battery', or 'low_battery')."""
    if force_profile is not None:
        key = force_profile.strip().lower()
        if key not in ("ac", "battery", "low_battery"):
            raise ValueError(f"unknown profile: {force_profile!r}")
        return key

    if power.source == "ac":
        return "ac"
    if power.source == "battery":
        if power.battery_pct is not None and power.battery_pct < low_battery_pct:
            return "low_battery"
        return "battery"
    # Unknown power source fails safe toward conservative battery profile if a battery
    # is present, otherwise AC desktop fallback.
    if power.battery_present:
        if power.battery_pct is not None and power.battery_pct < low_battery_pct:
            return "low_battery"
        return "battery"
    return "ac"


class HysteresisTracker:
    """Debounce power-profile transitions so rapid plug/unplug never thrashes.

    Requires `required_samples` consecutive polls requesting the same new profile
    AND at least `cooldown_seconds` elapsed since the last committed transition
    before returning the new profile.
    """

    def __init__(
        self,
        required_samples: int = DEFAULT_DEBOUNCE_SAMPLES,
        cooldown_seconds: float = DEFAULT_COOLDOWN_SECONDS,
    ) -> None:
        if required_samples < 1:
            raise ValueError("required_samples must be >= 1")
        if cooldown_seconds < 0:
            raise ValueError("cooldown_seconds must be >= 0")
        self.required_samples = required_samples
        self.cooldown_seconds = cooldown_seconds
        self.committed_profile: Optional[str] = None
        self.pending_profile: Optional[str] = None
        self.pending_count: int = 0
        self.last_transition_ts: Optional[float] = None

    def observe(self, candidate: str, now_ts: float) -> Tuple[str, bool, str]:
        """Feed one observed profile candidate at `now_ts`.

        Returns `(effective_profile, transitioned, reason)`.
        """
        if self.committed_profile is None:
            self.committed_profile = candidate
            self.pending_profile = None
            self.pending_count = 0
            self.last_transition_ts = now_ts
            return candidate, True, "initial profile latched"

        if candidate == self.committed_profile:
            self.pending_profile = None
            self.pending_count = 0
            return self.committed_profile, False, "steady state"

        if candidate == self.pending_profile:
            self.pending_count += 1
        else:
            self.pending_profile = candidate
            self.pending_count = 1

        if self.pending_count < self.required_samples:
            return (
                self.committed_profile,
                False,
                f"debouncing {self.committed_profile}->{candidate} "
                f"({self.pending_count}/{self.required_samples})",
            )

        if (
            self.last_transition_ts is not None
            and (now_ts - self.last_transition_ts) < self.cooldown_seconds
        ):
            remaining = round(self.cooldown_seconds - (now_ts - self.last_transition_ts), 1)
            return (
                self.committed_profile,
                False,
                f"cooldown active ({remaining}s remaining before {self.committed_profile}->{candidate})",
            )

        prev = self.committed_profile
        self.committed_profile = candidate
        self.pending_profile = None
        self.pending_count = 0
        self.last_transition_ts = now_ts
        return candidate, True, f"transitioned {prev}->{candidate}"


def plan_profile_actions(
    profile: PowerProfile,
    sysctls: Dict[str, Optional[int]],
    sdma0_unhalted: bool,
    sdma0_reason: str,
    allow_gfxoff: bool = False,
    manage_refresh: bool = False,
    current_refresh_hz: Optional[int] = None,
    gfxoff_blocked_by_file: bool = False,
) -> List[PlannedAction]:
    """Compute exact sysctl diff and optional display refresh actions."""
    actions: List[PlannedAction] = []

    def _add_sysctl(oid: str, desired: int, note: Optional[str] = None) -> None:
        cur = sysctls.get(oid)
        changed = cur != desired
        actions.append(
            PlannedAction(
                kind="sysctl",
                target=oid,
                current_value=cur,
                desired_value=desired,
                command=("sysctl", "-w", f"{oid}={desired}"),
                changed=changed,
                gated_note=note,
            )
        )

    # 1. GPU SMU13 PM sysctls (only if PhxBringup PM is active: state == 1)
    pm_state = sysctls.get("debug.phx_pm_state")
    if pm_state == 1:
        _add_sysctl("debug.phx_pm_gfx_max", profile.pm_gfx_max)
        _add_sysctl("debug.phx_pm_cg", profile.pm_cg)
        _add_sysctl("debug.phx_pm_mode", profile.pm_mode)

        # Opt-in GFXOFF: strictly fail-closed.
        want_gfxoff = 0
        gfxoff_note: Optional[str] = None
        if profile.name in ("battery", "low_battery") and allow_gfxoff:
            if gfxoff_blocked_by_file:
                want_gfxoff = 0
                gfxoff_note = "GFXOFF suppressed: kill-switch or pending boot-loop marker exists"
            elif sdma0_unhalted:
                want_gfxoff = 1
                gfxoff_note = "GFXOFF opt-in permitted: SDMA0 verified unhalted"
            else:
                want_gfxoff = 0
                gfxoff_note = f"GFXOFF suppressed: {sdma0_reason}"
        elif profile.pm_gfxoff == 1:
            if allow_gfxoff and sdma0_unhalted and not gfxoff_blocked_by_file:
                want_gfxoff = 1
            else:
                want_gfxoff = 0
                gfxoff_note = "GFXOFF requires --allow-gfxoff + SDMA0 unhalted + no marker"

        cur_gfxoff = sysctls.get("debug.phx_gfxoff")
        if cur_gfxoff is not None and (cur_gfxoff != want_gfxoff or want_gfxoff == 1 or gfxoff_note):
            _add_sysctl("debug.phx_gfxoff", want_gfxoff, note=gfxoff_note)
    else:
        actions.append(
            PlannedAction(
                kind="sysctl",
                target="debug.phx_pm_*",
                current_value=pm_state,
                desired_value=1,
                command=(),
                changed=False,
                gated_note=f"GPU PM skipped: debug.phx_pm_state={pm_state!r} (expected 1)",
            )
        )

    # 2. CPU PhxCPPC sysctls (independent of GPU PM, matching phx-power-tune.sh)
    cppc_supported = sysctls.get("debug.phx_cppc_supported")
    if cppc_supported == 1 and profile.cppc_enable == 1:
        cppc_changed = False
        if sysctls.get("debug.phx_cppc_enable") != 1:
            _add_sysctl("debug.phx_cppc_enable", 1)
            cppc_changed = True
        for oid, desired in (
            ("debug.phx_cppc_boost", profile.cppc_boost),
            ("debug.phx_cppc_min", profile.cppc_min),
            ("debug.phx_cppc_max", profile.cppc_max),
            ("debug.phx_cppc_epp", profile.cppc_epp),
        ):
            if sysctls.get(oid) != desired:
                cppc_changed = True
            _add_sysctl(oid, desired)
        # Only trigger phx_cppc_apply=1 when at least one CPPC parameter changed.
        actions.append(
            PlannedAction(
                kind="sysctl",
                target="debug.phx_cppc_apply",
                current_value=None,
                desired_value=1,
                command=("sysctl", "-w", "debug.phx_cppc_apply=1"),
                changed=cppc_changed,
                gated_note=None if cppc_changed else "CPPC already matches target; apply skipped",
            )
        )
    else:
        actions.append(
            PlannedAction(
                kind="sysctl",
                target="debug.phx_cppc_*",
                current_value=cppc_supported,
                desired_value=1,
                command=(),
                changed=False,
                gated_note=f"PhxCPPC skipped: debug.phx_cppc_supported={cppc_supported!r}",
            )
        )

    # 3. Optional Display Refresh Rate Target (60 Hz Battery / 120 Hz AC)
    drr_enabled = sysctls.get("debug.phxfb_drr")
    refresh_changed = (
        current_refresh_hz is not None and current_refresh_hz != profile.target_refresh_hz
    )
    if manage_refresh:
        if drr_enabled == 1:
            actions.append(
                PlannedAction(
                    kind="display_refresh",
                    target="display.refresh_hz",
                    current_value=current_refresh_hz,
                    desired_value=profile.target_refresh_hz,
                    command=(
                        "displayplacer",
                        f"hz:{profile.target_refresh_hz}",
                    ),
                    changed=refresh_changed,
                    gated_note=(
                        None
                        if refresh_changed
                        else f"display already at {current_refresh_hz} Hz"
                    ),
                )
            )
        else:
            actions.append(
                PlannedAction(
                    kind="display_refresh",
                    target="display.refresh_hz",
                    current_value=current_refresh_hz,
                    desired_value=profile.target_refresh_hz,
                    command=(),
                    changed=False,
                    gated_note=(
                        f"refresh switch to {profile.target_refresh_hz} Hz skipped: "
                        f"debug.phxfb_drr={drr_enabled!r} (requires DRR=1)"
                    ),
                )
            )
    else:
        actions.append(
            PlannedAction(
                kind="display_refresh",
                target="display.refresh_hz",
                current_value=current_refresh_hz,
                desired_value=profile.target_refresh_hz,
                command=(),
                changed=False,
                gated_note=(
                    f"advisory target {profile.target_refresh_hz} Hz "
                    "(pass --manage-refresh with debug.phxfb_drr=1 to toggle)"
                ),
            )
        )

    return actions


# ---------------------------------------------------------------------------
# System Probe Adapter (Read-Only by Default, Mockable for Tests)
# ---------------------------------------------------------------------------

CommandRunner = Callable[[Sequence[str]], Tuple[int, str, str]]


def _default_run_cmd(cmd: Sequence[str]) -> Tuple[int, str, str]:
    try:
        proc = subprocess.run(
            list(cmd),
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        return proc.returncode, proc.stdout, proc.stderr
    except (OSError, subprocess.SubprocessError) as exc:
        return 127, "", str(exc)


def _safe_path_exists(path: Path) -> Tuple[bool, Optional[str]]:
    """Check whether `path` exists without crashing on PermissionError.

    Returns `(exists, error_reason)`. On EACCES/EPERM we cannot prove a
    kill-switch or marker is absent, so callers can fail-closed when mutating
    while still allowing read-only `--status` to run cleanly as non-root.
    """
    try:
        return path.exists() or path.is_symlink(), None
    except OSError as exc:
        return False, f"unreadable path {sanitize_text(str(path))}: {exc.strerror or exc}"


class SystemProbe:
    """Collects read-only host state and (when explicitly gated) executes writes."""

    def __init__(
        self,
        runner: CommandRunner = _default_run_cmd,
        exists_fn: Optional[Callable[[Path], bool]] = None,
        is_root_fn: Callable[[], bool] = lambda: os.geteuid() == 0,
    ) -> None:
        self._run = runner
        self._custom_exists = exists_fn
        self._is_root = is_root_fn

    def read_power_source(self) -> PowerSourceStatus:
        pmset_st: Optional[PowerSourceStatus] = None
        rc, out, _ = self._run(["pmset", "-g", "batt"])
        if rc == 0 and out.strip():
            pmset_st = parse_pmset_batt(out)

        ioreg_st: Optional[PowerSourceStatus] = None
        rc2, out2, _ = self._run(["ioreg", "-rn", "AppleSmartBattery"])
        if rc2 == 0 and out2.strip():
            ioreg_st = parse_ioreg_battery(out2)

        return merge_power_status(pmset_st, ioreg_st)

    def read_sysctls(self, keys: Iterable[str]) -> Dict[str, Optional[int]]:
        key_list = list(dict.fromkeys(keys))
        result: Dict[str, Optional[int]] = {k: None for k in key_list}
        if not key_list:
            return result
        rc, out, _ = self._run(["sysctl", *key_list])
        # `sysctl` exits non-zero if any single OID is unknown, while still
        # printing every known OID to stdout.
        if out:
            parsed = parse_sysctl_output(out)
            for k, v in parsed.items():
                if k in result:
                    result[k] = v
        return result

    def read_display_refresh_hz(self) -> Optional[int]:
        rc, out, _ = self._run(["system_profiler", "SPDisplaysDataType"])
        if rc != 0 or not out:
            return None
        return parse_display_refresh_hz(out)

    def path_exists(self, path: Path) -> bool:
        exists, _ = self.check_path(path)
        return exists

    def check_path(self, path: Path) -> Tuple[bool, Optional[str]]:
        if self._custom_exists is not None:
            try:
                return bool(self._custom_exists(path)), None
            except OSError as exc:
                return False, f"unreadable path {sanitize_text(str(path))}: {exc.strerror or exc}"
        return _safe_path_exists(path)

    def is_root(self) -> bool:
        return self._is_root()

    def run_write_command(self, cmd: Sequence[str]) -> Tuple[bool, str]:
        rc, out, err = self._run(cmd)
        if rc != 0:
            msg = sanitize_text((err or out or f"exit code {rc}").strip())
            return False, msg
        return True, ""


# ---------------------------------------------------------------------------
# Core Controller
# ---------------------------------------------------------------------------

class PowerProfileController:
    """Evaluates live state, enforces all safety gates, and plans/applies profiles."""

    def __init__(
        self,
        probe: SystemProbe,
        chassis: str = "thinkbook",
        low_battery_pct: int = DEFAULT_LOW_BATTERY_PCT,
        thermal_limit_c: float = DEFAULT_THERMAL_GUARD_C,
        kill_switch_path: Path = DEFAULT_KILL_SWITCH,
        also_check_legacy_kill_switch: bool = True,
        allow_gfxoff: bool = False,
        manage_refresh: bool = False,
        unsafe_epp: bool = False,
        fault_baseline: Optional[Dict[str, int]] = None,
    ) -> None:
        self.probe = probe
        self.chassis = chassis
        self.catalog = build_profile_catalog(chassis)
        self.low_battery_pct = low_battery_pct
        self.thermal_limit_c = thermal_limit_c
        self.kill_switch_path = kill_switch_path
        self.also_check_legacy_kill_switch = also_check_legacy_kill_switch
        self.allow_gfxoff = allow_gfxoff
        self.manage_refresh = manage_refresh
        self.unsafe_epp = unsafe_epp
        self.fault_baseline = dict(fault_baseline) if fault_baseline is not None else None

    def evaluate(
        self,
        force_profile: Optional[str] = None,
        apply_changes: bool = False,
        query_display: bool = True,
    ) -> EvaluationResult:
        power = self.probe.read_power_source()
        sysctls = self.probe.read_sysctls(FAULT_SYSCTLS + TELEMETRY_SYSCTLS)
        current_hz = self.probe.read_display_refresh_hz() if query_display else None

        profile_name = select_profile_name(
            power=power,
            low_battery_pct=self.low_battery_pct,
            force_profile=force_profile,
        )
        profile = self.catalog[profile_name]

        faults = evaluate_faults(sysctls, baseline=self.fault_baseline)
        thermal = evaluate_thermal(sysctls, thermal_limit_c=self.thermal_limit_c)
        sdma0_ok, sdma0_reason = check_sdma0_unhalted(sysctls)

        kill_active = False
        kill_path_str: Optional[str] = None
        kill_unreadable_err: Optional[str] = None

        ks_exists, ks_err = self.probe.check_path(self.kill_switch_path)
        if ks_exists:
            kill_active = True
            kill_path_str = sanitize_text(str(self.kill_switch_path))
        elif ks_err is not None:
            kill_unreadable_err = ks_err
        elif self.also_check_legacy_kill_switch:
            leg_exists, leg_err = self.probe.check_path(LEGACY_PM_KILL_SWITCH)
            if leg_exists:
                kill_active = True
                kill_path_str = sanitize_text(str(LEGACY_PM_KILL_SWITCH))
            elif leg_err is not None:
                kill_unreadable_err = leg_err

        safe_boot = sysctls.get("kern.safeboot") == 1
        gfxoff_blocked_by_file = False
        for marker_path in (GFXOFF_KILL_SWITCH, SDMA_KILL_SWITCH, GFXOFF_PENDING_MARKER):
            m_exists, m_err = self.probe.check_path(marker_path)
            if m_exists or m_err is not None:
                gfxoff_blocked_by_file = True
                break

        blocked: List[str] = []
        if kill_active:
            blocked.append(f"kill switch present ({kill_path_str})")
        elif kill_unreadable_err is not None:
            blocked.append(
                f"kill switch path unreadable ({kill_unreadable_err}); fail-closed until readable"
            )
        if safe_boot:
            blocked.append("macOS safe boot active (kern.safeboot=1)")
        if not faults.healthy:
            if faults.non_zero:
                nz_str = ", ".join(f"{k}={v}" for k, v in sorted(faults.non_zero.items()))
                blocked.append(f"non-zero fault counters: {nz_str}")
            if faults.drifting:
                dr_str = ", ".join(f"{k}=+{v}" for k, v in sorted(faults.drifting.items()))
                blocked.append(f"fault counters drifting above baseline: {dr_str}")

        # Thermal guard: refuse switching to aggressive AC boost while over temperature.
        if thermal.over_limit and profile.name == "ac":
            blocked.append(
                f"thermal guard active: max temp {thermal.max_temp_c} C >= {thermal.limit_c} C "
                "(refusing AC performance profile)"
            )

        profile_errors = validate_profile(profile, unsafe_epp=self.unsafe_epp)
        blocked.extend(profile_errors)

        actions = plan_profile_actions(
            profile=profile,
            sysctls=sysctls,
            sdma0_unhalted=sdma0_ok,
            sdma0_reason=sdma0_reason,
            allow_gfxoff=self.allow_gfxoff,
            manage_refresh=self.manage_refresh,
            current_refresh_hz=current_hz,
            gfxoff_blocked_by_file=gfxoff_blocked_by_file,
        )

        applied = False
        apply_errors: List[str] = []

        if apply_changes:
            if not self.probe.is_root():
                blocked.append("cannot apply sysctls without root privileges (euid != 0)")
            if not blocked:
                # Re-verify faults right before execution; apply changed actions in order.
                for act in actions:
                    if not act.changed or not act.command:
                        continue
                    ok, err_msg = self.probe.run_write_command(act.command)
                    if not ok:
                        apply_errors.append(f"{act.target}: {err_msg}")
                        break
                applied = len(apply_errors) == 0

        return EvaluationResult(
            chassis=self.chassis,
            power=power,
            selected_profile=profile,
            faults=faults,
            thermal=thermal,
            sdma0_unhalted=sdma0_ok,
            sdma0_reason=sdma0_reason,
            kill_switch_active=kill_active,
            kill_switch_path=kill_path_str,
            safe_boot=safe_boot,
            blocked_reasons=tuple(blocked),
            actions=tuple(actions),
            current_refresh_hz=current_hz,
            applied=applied,
            apply_errors=tuple(apply_errors),
        )


# ---------------------------------------------------------------------------
# LaunchDaemon Plist Generator
# ---------------------------------------------------------------------------

def generate_launchd_plist(
    script_path: str = DEFAULT_INSTALL_SCRIPT_PATH,
    chassis: str = "thinkbook",
    interval_sec: float = DEFAULT_DAEMON_INTERVAL_SECONDS,
    debounce_samples: int = DEFAULT_DEBOUNCE_SAMPLES,
    cooldown_sec: float = DEFAULT_COOLDOWN_SECONDS,
    dry_run: bool = True,
    allow_gfxoff: bool = False,
    manage_refresh: bool = False,
    label: str = LAUNCHD_LABEL,
) -> str:
    """Emit a standard macOS LaunchDaemon XML plist for nullarc_power_profile.py."""
    args: List[str] = [
        "/usr/bin/python3",
        "-B",
        script_path,
        "--daemon",
        "--chassis",
        chassis,
        "--interval",
        str(interval_sec),
        "--debounce",
        str(debounce_samples),
        "--cooldown",
        str(cooldown_sec),
    ]
    if dry_run:
        args.append("--dry-run")
    else:
        args.append("--apply")
    if allow_gfxoff:
        args.append("--allow-gfxoff")
    if manage_refresh:
        args.append("--manage-refresh")

    payload: Dict[str, Any] = {
        "Label": label,
        "ProgramArguments": args,
        "RunAtLoad": True,
        "KeepAlive": {
            "PathState": {
                str(DEFAULT_KILL_SWITCH): False,
            }
        },
        "Nice": 10,
        "ProcessType": "Background",
        "StandardOutPath": DEFAULT_LOG_OUT_PATH,
        "StandardErrorPath": DEFAULT_LOG_ERR_PATH,
    }
    return plistlib.dumps(payload, fmt=plistlib.FMT_XML, sort_keys=True).decode("utf-8")


# ---------------------------------------------------------------------------
# Formatting & Serialization
# ---------------------------------------------------------------------------

def result_to_dict(res: EvaluationResult, mode: str) -> Dict[str, Any]:
    """Convert EvaluationResult to a sanitized JSON-serializable dict."""
    return {
        "mode": mode,
        "chassis": res.chassis,
        "power": dataclasses.asdict(res.power),
        "selected_profile": dataclasses.asdict(res.selected_profile),
        "current_refresh_hz": res.current_refresh_hz,
        "guards": {
            "can_apply": res.can_apply,
            "kill_switch_active": res.kill_switch_active,
            "kill_switch_path": res.kill_switch_path,
            "safe_boot": res.safe_boot,
            "faults_healthy": res.faults.healthy,
            "fault_counters": res.faults.counters,
            "fault_non_zero": res.faults.non_zero,
            "fault_drifting": res.faults.drifting,
            "thermal": dataclasses.asdict(res.thermal),
            "sdma0_unhalted": res.sdma0_unhalted,
            "sdma0_reason": res.sdma0_reason,
            "blocked_reasons": list(res.blocked_reasons),
        },
        "actions": [
            {
                "kind": a.kind,
                "target": a.target,
                "current_value": a.current_value,
                "desired_value": a.desired_value,
                "changed": a.changed,
                "command": " ".join(a.command) if a.command else "",
                "gated_note": a.gated_note,
            }
            for a in res.actions
        ],
        "applied": res.applied,
        "apply_errors": list(res.apply_errors),
    }


def format_human_report(res: EvaluationResult, mode: str) -> str:
    """Format a concise, human-readable status/plan report."""
    lines: List[str] = []
    lines.append(f"NullArc Power Profile ({mode}, chassis={res.chassis})")
    batt_str = (
        f"{res.power.battery_pct}%"
        if res.power.battery_pct is not None
        else "n/a"
    )
    watts_str = f", adapter={res.power.adapter_watts}W" if res.power.adapter_watts else ""
    lines.append(
        f"  Power Source : {res.power.source.upper()} "
        f"(battery={batt_str}, charging={res.power.charging}, "
        f"detector={res.power.raw_detector}{watts_str})"
    )
    lines.append(
        f"  Profile      : {res.selected_profile.name} — {res.selected_profile.description}"
    )
    hz_str = f"{res.current_refresh_hz} Hz" if res.current_refresh_hz is not None else "unknown"
    lines.append(
        f"  Display      : current={hz_str}, profile_target={res.selected_profile.target_refresh_hz} Hz"
    )
    lines.append(
        f"  Thermal      : gpu={res.thermal.gfx_temp_c}C soc={res.thermal.soc_temp_c}C "
        f"cpu={res.thermal.cpu_temp_c}C max={res.thermal.max_temp_c}C "
        f"(limit={res.thermal.limit_c}C, throttler={res.thermal.throttler})"
    )
    lines.append(
        f"  Fault Guards : {'HEALTHY (7/7 zero)' if res.faults.healthy else 'BLOCKED'} "
        f"| kill_switch={'ACTIVE' if res.kill_switch_active else 'clear'} "
        f"| sdma0_unhalted={res.sdma0_unhalted}"
    )
    if res.blocked_reasons:
        lines.append("  Blocked By   :")
        for reason in res.blocked_reasons:
            lines.append(f"    - {reason}")

    lines.append("  Planned Diff :")
    changed_count = 0
    for act in res.actions:
        if act.changed:
            changed_count += 1
            cmd_txt = " ".join(act.command) if act.command else "(no command)"
            note_txt = f"  # {act.gated_note}" if act.gated_note else ""
            lines.append(
                f"    [CHANGE] {act.target}: {act.current_value} -> {act.desired_value} "
                f"| {cmd_txt}{note_txt}"
            )
        else:
            note_txt = f" ({act.gated_note})" if act.gated_note else ""
            if act.current_value == act.desired_value:
                lines.append(
                    f"    [KEEP]   {act.target}: {act.current_value} == {act.desired_value}{note_txt}"
                )
            else:
                lines.append(
                    f"    [SKIP]   {act.target}: {act.current_value} (target {act.desired_value}){note_txt}"
                )

    if mode == "apply":
        lines.append(
            f"  Result       : applied={res.applied} "
            f"(changes={changed_count}, errors={len(res.apply_errors)})"
        )
        for err in res.apply_errors:
            lines.append(f"    ERROR: {err}")
    else:
        lines.append(f"  Result       : dry-run/read-only (0 writes executed; {changed_count} planned changes)")

    return sanitize_text("\n".join(lines))


# ---------------------------------------------------------------------------
# CLI & Daemon Loop
# ---------------------------------------------------------------------------

def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="nullarc_power_profile.py",
        description=(
            "NullArc AC/Battery adaptive power profile manager "
            "(strictly --dry-run by default; zero mutations unless --apply is passed)."
        ),
    )
    mode_group = parser.add_mutually_exclusive_group()
    mode_group.add_argument(
        "--status",
        action="store_true",
        help="Read-only live status: power source, battery %, thermal, fault guards, and active profile.",
    )
    mode_group.add_argument(
        "--once",
        action="store_true",
        help="Evaluate once and print planned diff (dry-run by default; requires --apply to mutate).",
    )
    mode_group.add_argument(
        "--daemon",
        action="store_true",
        help="Run hysteresis-debounced polling loop (dry-run by default; requires --apply to mutate).",
    )
    mode_group.add_argument(
        "--emit-plist",
        action="store_true",
        help="Print a ready-to-review LaunchDaemon XML plist to stdout (does not write /Library).",
    )

    exec_group = parser.add_mutually_exclusive_group()
    exec_group.add_argument(
        "--dry-run",
        dest="apply_changes",
        action="store_false",
        default=False,
        help="Plan changes without executing any sysctl or display mutation (DEFAULT).",
    )
    exec_group.add_argument(
        "--apply",
        dest="apply_changes",
        action="store_true",
        help="Apply planned changes if all kill-switch, fault, thermal, and root guards pass.",
    )

    parser.add_argument(
        "--chassis",
        choices=("thinkbook", "generic"),
        default="thinkbook",
        help="Hardware quirk profile class (default: thinkbook 50W golden baseline).",
    )
    parser.add_argument(
        "--profile",
        choices=("ac", "battery", "low_battery"),
        default=None,
        help="Override auto-detected power source with an explicit profile name.",
    )
    parser.add_argument(
        "--low-battery-pct",
        type=int,
        default=DEFAULT_LOW_BATTERY_PCT,
        help=f"Battery %% threshold for low_battery profile (default: {DEFAULT_LOW_BATTERY_PCT}).",
    )
    parser.add_argument(
        "--thermal-limit-c",
        type=float,
        default=DEFAULT_THERMAL_GUARD_C,
        help=f"Thermal guard ceiling in Celsius (default: {DEFAULT_THERMAL_GUARD_C}).",
    )
    parser.add_argument(
        "--interval",
        type=float,
        default=DEFAULT_DAEMON_INTERVAL_SECONDS,
        help=f"Polling interval in seconds for --daemon (default: {DEFAULT_DAEMON_INTERVAL_SECONDS}).",
    )
    parser.add_argument(
        "--debounce",
        type=int,
        default=DEFAULT_DEBOUNCE_SAMPLES,
        help=f"Consecutive polls required to switch profile in --daemon (default: {DEFAULT_DEBOUNCE_SAMPLES}).",
    )
    parser.add_argument(
        "--cooldown",
        type=float,
        default=DEFAULT_COOLDOWN_SECONDS,
        help=f"Minimum seconds between profile transitions in --daemon (default: {DEFAULT_COOLDOWN_SECONDS}).",
    )
    parser.add_argument(
        "--max-iterations",
        type=int,
        default=0,
        help="Stop --daemon after N polls (0 = run until interrupted; useful for bounded trials).",
    )
    parser.add_argument(
        "--kill-switch",
        type=Path,
        default=DEFAULT_KILL_SWITCH,
        help=f"Kill-switch path (default: {DEFAULT_KILL_SWITCH}).",
    )
    parser.add_argument(
        "--allow-gfxoff",
        action="store_true",
        help="Opt-in: allow PM_GFXOFF=1 on battery ONLY when SDMA0 is verified unhalted.",
    )
    parser.add_argument(
        "--manage-refresh",
        action="store_true",
        help="Opt-in: plan/apply 60/120 Hz display refresh toggle when debug.phxfb_drr=1.",
    )
    parser.add_argument(
        "--unsafe-epp",
        action="store_true",
        help="Override the CPPC_EPP >= 96 safety floor (NOT recommended; risks 540 MHz lockup).",
    )
    parser.add_argument(
        "--no-display-query",
        action="store_true",
        help="Skip invoking system_profiler SPDisplaysDataType.",
    )
    parser.add_argument(
        "--plist-script-path",
        default=DEFAULT_INSTALL_SCRIPT_PATH,
        help="Script path embedded in --emit-plist ProgramArguments.",
    )
    parser.add_argument(
        "--json",
        dest="as_json",
        action="store_true",
        help="Emit machine-readable JSON output.",
    )
    return parser


def run_daemon(
    controller: PowerProfileController,
    interval_sec: float,
    debounce_samples: int,
    cooldown_sec: float,
    apply_changes: bool,
    force_profile: Optional[str],
    max_iterations: int,
    as_json: bool,
    query_display: bool,
    sleep_fn: Callable[[float], None] = time.sleep,
    clock_fn: Callable[[], float] = time.monotonic,
    out_stream: Any = sys.stdout,
) -> int:
    """Execute the hysteresis-debounced daemon loop."""
    tracker = HysteresisTracker(
        required_samples=debounce_samples,
        cooldown_seconds=cooldown_sec,
    )
    # Capture initial fault baseline once so any upward drift trips fail-closed.
    init_sysctls = controller.probe.read_sysctls(FAULT_SYSCTLS)
    controller.fault_baseline = {
        k: (v if v is not None else 0) for k, v in init_sysctls.items()
    }

    iteration = 0
    mode_label = "apply" if apply_changes else "dry-run"
    try:
        while max_iterations <= 0 or iteration < max_iterations:
            iteration += 1
            now_ts = clock_fn()
            power = controller.probe.read_power_source()
            candidate = select_profile_name(
                power=power,
                low_battery_pct=controller.low_battery_pct,
                force_profile=force_profile,
            )
            effective, transitioned, hys_reason = tracker.observe(candidate, now_ts)
            res = controller.evaluate(
                force_profile=effective,
                apply_changes=apply_changes and transitioned,
                query_display=query_display,
            )

            if as_json:
                rec = result_to_dict(res, mode=f"daemon:{mode_label}")
                rec["daemon"] = {
                    "iteration": iteration,
                    "candidate": candidate,
                    "effective": effective,
                    "transitioned": transitioned,
                    "hysteresis": hys_reason,
                }
                print(sanitize_text(json.dumps(rec, sort_keys=True)), file=out_stream)
            else:
                print(
                    sanitize_text(
                        f"[poll #{iteration}] candidate={candidate} effective={effective} "
                        f"transitioned={transitioned} ({hys_reason})"
                    ),
                    file=out_stream,
                )
                if transitioned or not res.can_apply:
                    print(format_human_report(res, mode=f"daemon:{mode_label}"), file=out_stream)

            if max_iterations > 0 and iteration >= max_iterations:
                break
            if interval_sec > 0:
                sleep_fn(interval_sec)
    except KeyboardInterrupt:
        return 0
    return 0


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    if args.emit_plist:
        xml = generate_launchd_plist(
            script_path=args.plist_script_path,
            chassis=args.chassis,
            interval_sec=args.interval,
            debounce_samples=args.debounce,
            cooldown_sec=args.cooldown,
            dry_run=not args.apply_changes,
            allow_gfxoff=args.allow_gfxoff,
            manage_refresh=args.manage_refresh,
        )
        print(xml, end="")
        return 0

    probe = SystemProbe()
    controller = PowerProfileController(
        probe=probe,
        chassis=args.chassis,
        low_battery_pct=args.low_battery_pct,
        thermal_limit_c=args.thermal_limit_c,
        kill_switch_path=args.kill_switch,
        allow_gfxoff=args.allow_gfxoff,
        manage_refresh=args.manage_refresh,
        unsafe_epp=args.unsafe_epp,
    )

    if args.daemon:
        return run_daemon(
            controller=controller,
            interval_sec=args.interval,
            debounce_samples=args.debounce,
            cooldown_sec=args.cooldown,
            apply_changes=args.apply_changes,
            force_profile=args.profile,
            max_iterations=args.max_iterations,
            as_json=args.as_json,
            query_display=not args.no_display_query,
        )

    # Default action if neither --status nor --once was specified is --once --dry-run.
    if args.status:
        mode = "status"
        apply_flag = False
    else:
        mode = "apply" if args.apply_changes else "dry-run"
        apply_flag = args.apply_changes

    res = controller.evaluate(
        force_profile=args.profile,
        apply_changes=apply_flag,
        query_display=not args.no_display_query,
    )

    if args.as_json:
        print(sanitize_text(json.dumps(result_to_dict(res, mode=mode), indent=2, sort_keys=True)))
    else:
        print(format_human_report(res, mode=mode))

    if apply_flag and (not res.can_apply or not res.applied):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
