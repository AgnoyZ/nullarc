#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""NullArc Public Reproducible Performance & Stability Benchmark Dashboard.

Stdlib-only Python 3 benchmark aggregator and offline report generator for
NullArc on macOS RDNA 3 (gfx1103 / Radeon 780M).

Consumes one or more JSON result files from:
  - ``tools/nullarc_compat_matrix.py`` (schema ``nullarc-compat-matrix/1``)
  - ``tools/bench/nullarc_bench.sh`` (``tool == "nullarc_bench"``)
  - Standardized benchmark snapshots (schema ``nullarc-bench-snapshot/2``; legacy ``/1`` accepted)
  - Wave 4-6 report imports: G1-LIVE-REPORT text/JSON, P3B blit suite, Stage 3
    AIR->NIR + 2D texture report, VCN 4K GPUVM report, GPU sensor telemetry.

Compares across releases and backends:
  - Compute / Blit / Render backends:
      * RADV (baseline)
      * Native Compute (SPIR-V)
      * Native Compute (AIR->NIR->ACO)
      * Native Compute (AIR->NIR 2D Tex, NVMTL_AIR_COMPILER_TEX=1)
      * Native Blit (MEC CP-DMA, P3B 7/7 suite)
      * Native Render G0 / G0.5 / G1 (4-scene multi-layer compositor, 3-run)
    Metrics: speedup ratios vs RADV, median latency (ms), us/CB, bit/pixel exactness.
  - Media & Power (VCN 4.0.2):
      * 1080p / 4K HEVC Main10 / AV1 decode FPS + 4K GPUVM (H.264/HEVC/P010 refs/AV1),
        decode ms, CPU% reduction, STAPM watts, GFX/SoC/CPU temps, errors/resets/BO drain.
  - Desktop Smoothness (120 Hz WindowServer) + GPU Sensors:
      * P50/P95/P99 frame times (ms), zero-copy hit rate (%), 7 fault sysctl drift
        (hard-flags any non-zero fault drift or WindowServer PID change in red),
        SMCPhxSensor TG0D/PCPG + IOAccelerator clocks/power telemetry.
  - Release-over-Release Regression Gate (``--fail-on-regression <pct>``):
      * Exits non-zero if latency regresses past ``<pct>%``, FPS drops past ``<pct>%``,
        any fault counter increments (> 0 or negative reset), or WindowServer PID drifts.

Outputs:
  - GitHub-flavored Markdown report with ASCII/Mermaid summary + release-notes tables
  - Self-contained single-file offline HTML dashboard with inline SVG comparison charts
    (zero external CDN dependencies, dark/light theme friendly, ``--out-html``)
  - Optional normalized sanitized JSON bundle (schema ``nullarc-bench-dashboard/2``)

Strict PII sanitization is applied before writing any output (strips usernames, home
paths, hostnames, SMBIOS/platform serials, UUIDs, MAC addresses, private IPv4s, and
email addresses). ``--dry-run`` is 100% offline (synthetic Wave 4-6 fixture, 0 GPU
submissions). ``--live`` is strictly opt-in with explicit acknowledgement, Wave32
interlock verification, and a fail-closed 7-fault sysctl + WindowServer PID guard.
"""

from __future__ import annotations

import argparse
import dataclasses
import datetime as _dt
import html as _html
import json
import math
import os
import pathlib
import re
import subprocess
import sys
from typing import Any, Mapping, Sequence

# --------------------------------------------------------------------------- #
# Constants & Canonical Schema
# --------------------------------------------------------------------------- #

SNAPSHOT_SCHEMA_VERSION = "nullarc-bench-snapshot/2"
LEGACY_SNAPSHOT_SCHEMA_VERSION = "nullarc-bench-snapshot/1"
DASHBOARD_REPORT_SCHEMA = "nullarc-bench-dashboard/2"
COMPAT_MATRIX_SCHEMA = "nullarc-compat-matrix/1"
G1_REPORT_SCHEMA = "nullarc-g1-report/1"
BLIT_REPORT_SCHEMA = "nullarc-blit-report/1"
AIR_NIR_REPORT_SCHEMA = "nullarc-air-nir-report/1"
VCN_REPORT_SCHEMA = "nullarc-vcn-report/1"
EXPECTED_KEXT_BUILD = 36

# Native Render G1 multi-layer WindowServer compositor suite (4 scenes).
G1_SCENES: tuple[str, ...] = (
    "ws-desktop-bg-window",
    "ws-three-layer-stack",
    "ws-rounded-window-clip",
    "ws-fallback-rejection",
)
G1_SCENE_ALIASES: dict[str, str] = {
    "desktop": "ws-desktop-bg-window",
    "stack": "ws-three-layer-stack",
    "rounded": "ws-rounded-window-clip",
    "fallback": "ws-fallback-rejection",
    "ws-desktop-bg-window": "ws-desktop-bg-window",
    "ws-three-layer-stack": "ws-three-layer-stack",
    "ws-rounded-window-clip": "ws-rounded-window-clip",
    "ws-fallback-rejection": "ws-fallback-rejection",
}
G1_DEFAULT_RUNS = 3

# Native Compute P3B native blit 7/7 suite.
BLIT_SUITE_CASES: tuple[str, ...] = (
    "copy_from_buffer",
    "fill_buffer",
    "buffer_to_2d_texture",
    "2d_texture_to_2d_texture",
    "2d_texture_to_buffer",
    "blit_compute_blit",
    "fallback_unaligned_fill",
)

# Phase 11 documented AIR->NIR coverage baselines (offline reference only).
AIR_NIR_REFERENCE = {
    "pure_buffer_covered": 894,
    "pure_buffer_total": 900,
    "pure_buffer_overall_covered": 882,
    "pure_buffer_overall_total": 1196,
    "tex_covered": 665,
    "tex_total": 744,
    "tex_pure_2d_covered": 574,
    "tex_pure_2d_total": 576,
    "graphics_covered": 48,
    "graphics_total": 113,
}

# Native Render G1 Metal API opt-in probe scenes (PR #127).
G1_METAL_SCENES: tuple[str, ...] = (
    "solid_quad",
    "textured_quad",
    "rounded_rect_clip",
)

# Native Render G2 3D standalone probe scenes (PR #124).
G2_STANDALONE_SCENES: tuple[str, ...] = (
    "3d-indexed-triangle-color",
    "3d-depth-occlusion",
    "3d-mrt2-dual-target",
    "3d-fallback-rejection",
)

# Native Render G2 Metal API 3D opt-in probe checks (PR #129: 5 scenes / 6 checks).
G2_METAL_SCENES: tuple[str, ...] = (
    "vbo_triangle",
    "indexed_quad_u16",
    "indexed_quad_u32",
    "depth_d32f_overlap",
    "stencil_mrt",
    "failclosed_d16_depth",
)

G1_METAL_REPORT_SCHEMA = "nullarc-g1-metal-report/1"
G2_REPORT_SCHEMA = "nullarc-g2-report/1"
TESS_GATE_REPORT_SCHEMA = "nullarc-tess-gate-report/1"

# All 7 Phx / VCN / Zero-Copy fault sysctls monitored by NullArc harnesses.
FAULT_SYSCTLS: tuple[str, ...] = (
    "debug.phx_pm_errors",
    "debug.phx_hang_kills",
    "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults",
    "debug.phxfb_zc_faults",
    "debug.phx_vcn_errors",
    "debug.phx_vcn_resets",
)

BACKEND_CANONICAL_ORDER: tuple[str, ...] = (
    "radv",
    "native_compute_spirv",
    "native_compute_air_nir",
    "native_compute_air_nir_tex",
    "native_blit",
    "native_render_g0",
    "native_render_g05",
    "native_render_g1",
    "native_render_g1_metal",
    "native_render_g2",
    "native_render_g2_metal",
)

BACKEND_LABELS: dict[str, str] = {
    "radv": "RADV (Baseline)",
    "native_compute_spirv": "Native Compute (SPIR-V)",
    "native_compute_air_nir": "Native Compute (AIR->NIR->ACO)",
    "native_compute_air_nir_tex": "Native Compute (AIR->NIR 2D Tex)",
    "native_blit": "Native Blit (CP-DMA)",
    "native_render_g0": "Native Render G0",
    "native_render_g05": "Native Render G0.5",
    "native_render_g1": "Native Render G1 (Compositor)",
    "native_render_g1_metal": "Native Render G1 (Metal Opt-In)",
    "native_render_g2": "Native Render G2 (3D IP_GFX)",
    "native_render_g2_metal": "Native Render G2 (Metal 3D Opt-In)",
}

BACKEND_COLORS: dict[str, str] = {
    "radv": "#64748b",
    "native_compute_spirv": "#2563eb",
    "native_compute_air_nir": "#10b981",
    "native_compute_air_nir_tex": "#06b6d4",
    "native_blit": "#8b5cf6",
    "native_render_g0": "#f59e0b",
    "native_render_g05": "#ec4899",
    "native_render_g1": "#14b8a6",
    "native_render_g1_metal": "#0d9488",
    "native_render_g2": "#f97316",
    "native_render_g2_metal": "#ea580c",
}

_BACKEND_ALIASES: dict[str, str] = {
    "radv": "radv",
    "default": "radv",
    "radv_baseline": "radv",
    "native": "native_compute_spirv",
    "native_spirv": "native_compute_spirv",
    "native_compute": "native_compute_spirv",
    "native_compute_spirv": "native_compute_spirv",
    "native_set0": "native_compute_spirv",
    "native_air_nir": "native_compute_air_nir",
    "native_compute_air_nir": "native_compute_air_nir",
    "air_nir": "native_compute_air_nir",
    "air_nir_aco": "native_compute_air_nir",
    "nir": "native_compute_air_nir",
    "native_blit": "native_blit",
    "blit": "native_blit",
    "cp_dma": "native_blit",
    "native_render_g0": "native_render_g0",
    "render_g0": "native_render_g0",
    "g0": "native_render_g0",
    "native_render_g05": "native_render_g05",
    "render_g05": "native_render_g05",
    "render_g0.5": "native_render_g05",
    "g05": "native_render_g05",
    "g0.5": "native_render_g05",
    "native_render_g1": "native_render_g1",
    "render_g1": "native_render_g1",
    "g1": "native_render_g1",
    "g1_compositor": "native_render_g1",
    "ws_g1": "native_render_g1",
    "native_render_g1_metal": "native_render_g1_metal",
    "g1_metal": "native_render_g1_metal",
    "metal_g1": "native_render_g1_metal",
    "native_render_g2": "native_render_g2",
    "render_g2": "native_render_g2",
    "g2": "native_render_g2",
    "g2_3d": "native_render_g2",
    "native_render_g2_metal": "native_render_g2_metal",
    "g2_metal": "native_render_g2_metal",
    "metal_g2": "native_render_g2_metal",
    "native_compute_air_nir_tex": "native_compute_air_nir_tex",
    "native_air_nir_tex": "native_compute_air_nir_tex",
    "air_nir_tex": "native_compute_air_nir_tex",
    "native_tex": "native_compute_air_nir_tex",
    "air_nir_2d_tex": "native_compute_air_nir_tex",
}

# Map compat-matrix case_ids to normalized (workload, backend) pairs.
_COMPAT_CASE_BACKEND_MAP: dict[str, tuple[str, str]] = {
    "compute_metal_e2e_radv": ("metal_compute_e2e", "radv"),
    "compute_metal_e2e_native": ("metal_compute_e2e", "native_compute_spirv"),
    "compute_metal_e2e_air_nir": ("metal_compute_e2e", "native_compute_air_nir"),
    "compute_air_nir_tex_probe": ("metal_air_tex_probe", "native_compute_air_nir_tex"),
    "compute_air_nir_tex_copy_f32": ("tex_copy_f32", "native_compute_air_nir_tex"),
    "compute_air_nir_tex_sample_f32": ("tex_sample_f32", "native_compute_air_nir_tex"),
    "compute_mps_wave32_microbench": ("mps_wave32_microbench", "radv"),
    "compute_llama_cpp_metal": ("llama_cpp_metal", "radv"),
    "compute_mlx_metal_smoke": ("mlx_metal_smoke", "radv"),
    "render_native_g0_probe": ("offscreen_solid_quad", "native_render_g0"),
    "render_native_g05_probe": ("offscreen_textured_quad", "native_render_g05"),
    "render_native_g1_probe": ("ws_compositor_g1", "native_render_g1"),
    "render_native_g1_metal_probe": ("metal_g1_optin_probe", "native_render_g1_metal"),
    "render_native_g1_desktop": ("ws-desktop-bg-window", "native_render_g1"),
    "render_native_g1_stack": ("ws-three-layer-stack", "native_render_g1"),
    "render_native_g1_rounded": ("ws-rounded-window-clip", "native_render_g1"),
    "render_native_g1_fallback": ("ws-fallback-rejection", "native_render_g1"),
    "render_native_g2_probe": ("native_g2_3d_probe", "native_render_g2"),
    "render_native_g2_metal_probe": ("metal_g2_3d_optin_probe", "native_render_g2_metal"),
    "blit_native_metal_e2e": ("metal_blit_e2e", "native_blit"),
    "blit_compute_blit": ("blit_compute_blit", "native_blit"),
    "blit_fallback_unaligned_fill": ("fallback_unaligned_fill", "native_blit"),
}


# --------------------------------------------------------------------------- #
# Strict PII Scrubber (defense-in-depth, zero external deps)
# --------------------------------------------------------------------------- #

_MAC_ADDR_RE = re.compile(r"\b(?:[0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}\b")
_USER_HOME_RE = re.compile(r"/(?:Users|home)/(?!Shared(?:/|$))([A-Za-z0-9._-]+)")
_WIN_USER_HOME_RE = re.compile(r"(?i)[A-Z]:\\Users\\(?!Public(?:\\|$))([A-Za-z0-9._-]+)")
_SERIAL_KV_RE = re.compile(
    r"(?i)(\b(?:serial(?:\s*number)?|IOPlatformSerialNumber|SMBIOSSerial|MLB|ROM|"
    r"SystemSerialNumber|BoardSerialNumber|HardwareSerial)\s*[:=]\s*['\"]?)"
    r"([A-Za-z0-9-]{6,36})"
)
_EMAIL_RE = re.compile(r"\b[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}\b")
_IPV4_PRIVATE_RE = re.compile(
    r"\b(?:10\.\d{1,3}\.\d{1,3}\.\d{1,3}|"
    r"192\.168\.\d{1,3}\.\d{1,3}|"
    r"172\.(?:1[6-9]|2\d|3[01])\.\d{1,3}\.\d{1,3})\b"
)
_UUID_RE = re.compile(
    r"\b[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}\b"
)
_SMBIOS_UUID_KV_RE = re.compile(
    r"(?i)(\b(?:IOPlatformUUID|SMBIOSUUID|HardwareUUID|SystemUUID|host_uuid)\s*[:=]\s*['\"]?)"
    r"([0-9A-Fa-f-]{16,40})"
)
_PRIVATE_PATH_RE = re.compile(r"/private/var/folders/[A-Za-z0-9_./-]+")


def scrub_pii_text(
    text: str,
    *,
    usernames: Sequence[str] = (),
    hostnames: Sequence[str] = (),
    serials: Sequence[str] = (),
    scrub_uuids: bool = True,
) -> str:
    """Strip PII tokens (usernames, private paths, serials, UUIDs, MACs, IPs, emails)."""
    out = text
    out = _USER_HOME_RE.sub("/Users/<REDACTED_USER>", out)
    out = _WIN_USER_HOME_RE.sub(r"C:\\Users\\<REDACTED_USER>", out)
    out = _PRIVATE_PATH_RE.sub("/private/var/folders/<REDACTED_PATH>", out)
    out = _MAC_ADDR_RE.sub("<REDACTED_MAC>", out)
    out = _EMAIL_RE.sub("<REDACTED_EMAIL>", out)
    out = _SMBIOS_UUID_KV_RE.sub(r"\1<REDACTED_UUID>", out)
    out = _SERIAL_KV_RE.sub(r"\1<REDACTED_SERIAL>", out)
    out = _IPV4_PRIVATE_RE.sub("<REDACTED_IP>", out)
    if scrub_uuids:
        out = _UUID_RE.sub("<REDACTED_UUID>", out)

    for serial in sorted({s for s in serials if s and len(s) >= 6}, key=len, reverse=True):
        out = out.replace(serial, "<REDACTED_SERIAL>")
    for host in sorted({h for h in hostnames if h and len(h) >= 3}, key=len, reverse=True):
        out = re.sub(rf"(?<![A-Za-z0-9_.-]){re.escape(host)}(?![A-Za-z0-9_.-])", "<REDACTED_HOST>", out, flags=re.IGNORECASE)
    for user in sorted(
        {u for u in usernames if u and len(u) >= 2 and u not in ("root", "Shared", "wheel", "radv", "native")},
        key=len,
        reverse=True,
    ):
        out = re.sub(rf"(?<![A-Za-z0-9_]){re.escape(user)}(?![A-Za-z0-9_])", "<REDACTED_USER>", out)
    return out


def scrub_pii_obj(
    obj: Any,
    *,
    usernames: Sequence[str] = (),
    hostnames: Sequence[str] = (),
    serials: Sequence[str] = (),
    scrub_uuids: bool = True,
) -> Any:
    """Recursively scrub PII from strings, lists, and dicts."""
    if isinstance(obj, str):
        return scrub_pii_text(
            obj,
            usernames=usernames,
            hostnames=hostnames,
            serials=serials,
            scrub_uuids=scrub_uuids,
        )
    if isinstance(obj, list):
        return [
            scrub_pii_obj(
                v,
                usernames=usernames,
                hostnames=hostnames,
                serials=serials,
                scrub_uuids=scrub_uuids,
            )
            for v in obj
        ]
    if isinstance(obj, tuple):
        return tuple(
            scrub_pii_obj(
                v,
                usernames=usernames,
                hostnames=hostnames,
                serials=serials,
                scrub_uuids=scrub_uuids,
            )
            for v in obj
        )
    if isinstance(obj, dict):
        return {
            scrub_pii_text(
                str(k),
                usernames=usernames,
                hostnames=hostnames,
                serials=serials,
                scrub_uuids=scrub_uuids,
            ): scrub_pii_obj(
                v,
                usernames=usernames,
                hostnames=hostnames,
                serials=serials,
                scrub_uuids=scrub_uuids,
            )
            for k, v in obj.items()
        }
    return obj


# --------------------------------------------------------------------------- #
# Data Model (Normalized Multi-Release Benchmark Snapshots)
# --------------------------------------------------------------------------- #

def normalize_backend(name: str) -> str:
    key = re.sub(r"[\s\-/>]+", "_", name.strip().lower()).strip("_")
    return _BACKEND_ALIASES.get(key, key)


def backend_display_name(backend: str) -> str:
    canon = normalize_backend(backend)
    return BACKEND_LABELS.get(canon, backend)


def backend_sort_key(backend: str) -> tuple[int, str]:
    canon = normalize_backend(backend)
    if canon in BACKEND_CANONICAL_ORDER:
        return (BACKEND_CANONICAL_ORDER.index(canon), canon)
    return (len(BACKEND_CANONICAL_ORDER), canon)


def _to_float(val: Any) -> float | None:
    if val is None or isinstance(val, bool):
        return None
    if isinstance(val, (int, float)):
        f = float(val)
        return None if (math.isnan(f) or math.isinf(f)) else f
    if isinstance(val, str):
        s = val.strip()
        if not s:
            return None
        try:
            f = float(s)
            return None if (math.isnan(f) or math.isinf(f)) else f
        except ValueError:
            return None
    return None


def _to_int(val: Any) -> int | None:
    if val is None or isinstance(val, bool):
        return None
    if isinstance(val, int):
        return val
    if isinstance(val, float) and val.is_integer():
        return int(val)
    if isinstance(val, str) and re.fullmatch(r"-?\d+", val.strip()):
        return int(val.strip())
    return None


def _to_bool(val: Any) -> bool | None:
    if isinstance(val, bool):
        return val
    if isinstance(val, int) and val in (0, 1):
        return bool(val)
    if isinstance(val, str):
        low = val.strip().lower()
        if low in ("true", "yes", "pass", "ok", "1", "exact", "bit-exact"):
            return True
        if low in ("false", "no", "fail", "0", "mismatch"):
            return False
    return None


def _compat_status_bit_exact(status: str) -> bool | None:
    """Map a compat-matrix case status to bit-exactness.

    Only an executed PASS row is bit-exact (True); FAIL/ABORTED rows are
    explicit correctness/status failures (False); SKIPPED/PLANNED rows were
    not executed and remain unknown (None). This keeps documented SKIPPED
    interactive observers (e.g. ``video_uuremote_vcn_observer`` with no active
    remote stream) informational instead of misclassifying them as
    ``bit_exact=False`` regressions.
    """
    norm = (status or "").strip().upper()
    if norm == "PASS":
        return True
    if norm in ("FAIL", "ABORTED"):
        return False
    return None


@dataclasses.dataclass(frozen=True)
class BackendBenchEntry:
    workload: str
    backend: str
    category: str = "compute"  # compute | blit | render
    latency_ms: float | None = None
    us_per_cb: float | None = None
    throughput: float | None = None
    throughput_unit: str = ""
    bit_exact: bool | None = None
    status: str = "PASS"
    notes: str = ""

    def to_dict(self) -> dict[str, Any]:
        return dataclasses.asdict(self)


@dataclasses.dataclass(frozen=True)
class MediaBenchEntry:
    workload: str
    codec: str
    resolution: str
    decode_fps: float | None = None
    cpu_pct_hw: float | None = None
    cpu_pct_sw: float | None = None
    cpu_reduction_pct: float | None = None
    stapm_watts: float | None = None
    gfx_temp_c: float | None = None
    soc_temp_c: float | None = None
    cpu_temp_c: float | None = None
    vcn_decodes_delta: int | None = None
    bit_exact: bool | None = None
    status: str = "PASS"
    notes: str = ""
    decode_ms: float | None = None
    pixel_format: str = ""
    refs: int | None = None
    gpuvm_enabled: bool | None = None
    vcn_errors_delta: int | None = None
    vcn_resets_delta: int | None = None
    bo_drain: int | None = None

    @property
    def computed_cpu_reduction_pct(self) -> float | None:
        if self.cpu_reduction_pct is not None:
            return self.cpu_reduction_pct
        if self.cpu_pct_sw is not None and self.cpu_pct_hw is not None and self.cpu_pct_sw > 0:
            return round(((self.cpu_pct_sw - self.cpu_pct_hw) / self.cpu_pct_sw) * 100.0, 2)
        return None

    @property
    def computed_decode_ms(self) -> float | None:
        if self.decode_ms is not None:
            return self.decode_ms
        if self.decode_fps is not None and self.decode_fps > 0:
            return round(1000.0 / self.decode_fps, 3)
        return None

    def to_dict(self) -> dict[str, Any]:
        d = dataclasses.asdict(self)
        d["computed_cpu_reduction_pct"] = self.computed_cpu_reduction_pct
        d["computed_decode_ms"] = self.computed_decode_ms
        return d


@dataclasses.dataclass(frozen=True)
class DesktopSmoothnessMetrics:
    refresh_hz: float | None = None
    p50_frame_ms: float | None = None
    p95_frame_ms: float | None = None
    p99_frame_ms: float | None = None
    zc_hit_rate_pct: float | None = None
    zc_flips: int | None = None
    zc_fallbacks: int | None = None
    vbl_late_avg_us: float | None = None
    windowserver_pid_stable: bool | None = None
    fault_deltas: dict[str, int | None] = dataclasses.field(default_factory=dict)

    @property
    def fault_drift_keys(self) -> tuple[str, ...]:
        bad: list[str] = []
        for k in FAULT_SYSCTLS:
            v = self.fault_deltas.get(k)
            if v is not None and v != 0:
                bad.append(k)
        for k, v in sorted(self.fault_deltas.items()):
            if k not in FAULT_SYSCTLS and v is not None and v != 0:
                bad.append(k)
        return tuple(bad)

    @property
    def has_fault_drift(self) -> bool:
        return len(self.fault_drift_keys) > 0 or (self.windowserver_pid_stable is False)

    @property
    def total_fault_increments(self) -> int:
        return sum(v for v in self.fault_deltas.values() if isinstance(v, int) and v > 0)

    def to_dict(self) -> dict[str, Any]:
        d = dataclasses.asdict(self)
        d["has_fault_drift"] = self.has_fault_drift
        d["fault_drift_keys"] = list(self.fault_drift_keys)
        d["total_fault_increments"] = self.total_fault_increments
        return d


@dataclasses.dataclass(frozen=True)
class RenderG1SceneResult:
    """One Native Render G1 multi-layer compositor scene measurement/result."""

    scene: str
    tier: str = ""
    run: int = 0
    status: str = "PASS"
    gpu_ms: float | None = None
    total_pixels: int | None = None
    exact_pixels: int | None = None
    within_tol_pixels: int | None = None
    tol_lsb: int | None = None
    max_delta: int | None = None
    pad_bytes: int | None = None
    pad_corruptions: int | None = None
    fence_ok: bool | None = None
    ib_dwords: int | None = None
    dry_run: bool = False
    notes: str = ""

    def to_dict(self) -> dict[str, Any]:
        return dataclasses.asdict(self)


@dataclasses.dataclass(frozen=True)
class RenderG1Summary:
    """Aggregated per-scene G1 result across repeatability runs."""

    scene: str
    runs: int
    status: str
    gpu_ms_median: float | None
    gpu_ms_min: float | None
    gpu_ms_max: float | None
    gpu_ms_spread_pct: float | None
    total_pixels: int | None
    exact_pixels: int | None
    within_tol_pixels: int | None
    tol_lsb: int | None
    max_delta: int | None
    pad_bytes: int | None
    pad_corruptions: int | None
    fence_ok: bool | None
    repeatable: bool | None
    tier: str = ""
    dry_run: bool = False
    notes: str = ""

    def to_dict(self) -> dict[str, Any]:
        return dataclasses.asdict(self)


@dataclasses.dataclass(frozen=True)
class BlitCaseResult:
    name: str
    passed: bool | None = None
    notes: str = ""

    def to_dict(self) -> dict[str, Any]:
        return dataclasses.asdict(self)


@dataclasses.dataclass(frozen=True)
class BlitSuiteReport:
    """Native Compute P3B 7/7 native blit + cross-queue coherence suite."""

    tests_total: int = 7
    cases: tuple[BlitCaseResult, ...] = ()
    native_latency_ms: float | None = None
    radv_latency_ms: float | None = None
    throughput_mib_s: float | None = None
    status: str = "PASS"
    notes: str = ""

    @property
    def tests_passed(self) -> int:
        return sum(1 for c in self.cases if c.passed is True)

    @property
    def case_map(self) -> dict[str, bool | None]:
        return {c.name: c.passed for c in self.cases}

    @property
    def blit_compute_blit(self) -> bool | None:
        return self.case_map.get("blit_compute_blit")

    @property
    def fallback_unaligned_fill(self) -> bool | None:
        return self.case_map.get("fallback_unaligned_fill")

    @property
    def all_pass(self) -> bool:
        return (
            self.tests_total > 0
            and self.tests_passed >= self.tests_total
            and not any(c.passed is False for c in self.cases)
            and self.status.upper() != "FAIL"
        )

    @property
    def native_speedup_vs_radv(self) -> float | None:
        return compute_speedup(self.radv_latency_ms, self.native_latency_ms)

    def to_dict(self) -> dict[str, Any]:
        return {
            "tests_total": self.tests_total,
            "tests_passed": self.tests_passed,
            "all_pass": self.all_pass,
            "cases": [c.to_dict() for c in self.cases],
            "blit_compute_blit": self.blit_compute_blit,
            "fallback_unaligned_fill": self.fallback_unaligned_fill,
            "native_latency_ms": self.native_latency_ms,
            "radv_latency_ms": self.radv_latency_ms,
            "native_speedup_vs_radv": self.native_speedup_vs_radv,
            "throughput_mib_s": self.throughput_mib_s,
            "status": self.status,
            "notes": self.notes,
        }


@dataclasses.dataclass(frozen=True)
class AirNirTexKernelResult:
    kernel: str
    native_ms: float | None = None
    radv_ms: float | None = None
    bit_exact: bool | None = None
    status: str = "PASS"
    notes: str = ""

    @property
    def speedup_vs_radv(self) -> float | None:
        return compute_speedup(self.radv_ms, self.native_ms)

    def to_dict(self) -> dict[str, Any]:
        d = dataclasses.asdict(self)
        d["speedup_vs_radv"] = self.speedup_vs_radv
        return d


@dataclasses.dataclass(frozen=True)
class AirNirReport:
    """Stage 3 AIR->NIR compute + Phase 10 opt-in 2D texture (NVMTL_AIR_COMPILER_TEX=1)."""

    radv_compute_ms: float | None = None
    native_compute_ms: float | None = None
    native_air_nir_ms: float | None = None
    air_nir_attempts: int | None = None
    air_nir_hits: int | None = None
    air_nir_fallbacks: int | None = None
    compile_failures: int | None = None
    crashes: int | None = None
    pure_buffer_covered: int | None = None
    pure_buffer_total: int | None = None
    pure_buffer_overall_covered: int | None = None
    pure_buffer_overall_total: int | None = None
    tex_opt_in_enabled: bool | None = None
    tex_covered: int | None = None
    tex_total: int | None = None
    tex_pre_phase10_covered: int | None = None
    tex_probe: tuple[AirNirTexKernelResult, ...] = ()
    status: str = "PASS"
    notes: str = ""

    @property
    def hit_rate_pct(self) -> float | None:
        denom = self.air_nir_attempts
        if denom is None and self.air_nir_hits is not None and self.air_nir_fallbacks is not None:
            denom = self.air_nir_hits + self.air_nir_fallbacks
        if denom is not None and denom > 0 and self.air_nir_hits is not None:
            return round((self.air_nir_hits / denom) * 100.0, 2)
        return None

    @property
    def pure_buffer_self_contained_pct(self) -> float | None:
        if self.pure_buffer_covered is not None and self.pure_buffer_total:
            return round((self.pure_buffer_covered / self.pure_buffer_total) * 100.0, 1)
        return None

    @property
    def pure_buffer_overall_pct(self) -> float | None:
        if self.pure_buffer_overall_covered is not None and self.pure_buffer_overall_total:
            return round((self.pure_buffer_overall_covered / self.pure_buffer_overall_total) * 100.0, 1)
        return None

    @property
    def tex_coverage_pct(self) -> float | None:
        if self.tex_covered is not None and self.tex_total:
            return round((self.tex_covered / self.tex_total) * 100.0, 1)
        return None

    @property
    def best_native_ms(self) -> float | None:
        return self.native_air_nir_ms if self.native_air_nir_ms is not None else self.native_compute_ms

    @property
    def native_speedup_vs_radv(self) -> float | None:
        return compute_speedup(self.radv_compute_ms, self.best_native_ms)

    def to_dict(self) -> dict[str, Any]:
        d = dataclasses.asdict(self)
        d["hit_rate_pct"] = self.hit_rate_pct
        d["pure_buffer_self_contained_pct"] = self.pure_buffer_self_contained_pct
        d["pure_buffer_overall_pct"] = self.pure_buffer_overall_pct
        d["tex_coverage_pct"] = self.tex_coverage_pct
        d["native_speedup_vs_radv"] = self.native_speedup_vs_radv
        d["tex_probe"] = [k.to_dict() for k in self.tex_probe]
        return d


@dataclasses.dataclass(frozen=True)
class GpuSensorTelemetry:
    """GPU sensor telemetry from SMCPhxSensor (TG0D/PCPG) + IOAccelerator + PhxBringup."""

    smc_tg0d_c: float | None = None
    smc_pcpg_w: float | None = None
    ioaccel_gpu_core_clock_mhz: float | None = None
    ioaccel_gpu_memory_clock_mhz: float | None = None
    ioaccel_temp_c: float | None = None
    ioaccel_total_power_w: float | None = None
    gfxclk_mhz: float | None = None
    gpu_busy_pct: float | None = None
    apu_watts: float | None = None
    gfx_temp_c: float | None = None
    soc_temp_c: float | None = None
    cpu_temp_c: float | None = None
    vram_used_bytes: int | None = None
    nmtrust_passed: int | None = None
    notes: str = ""

    def to_dict(self) -> dict[str, Any]:
        return dataclasses.asdict(self)


@dataclasses.dataclass(frozen=True)
class RenderG1MetalSceneResult:
    """One Native Render G1 Metal opt-in API probe scene result (tools/metal_native_render_g1_probe.m)."""

    scene: str
    mode: str = "optin"  # optin | control | dry-run
    status: str = "PASS"
    pixels: int | None = None
    exact_pixels: int | None = None
    elapsed_ms: float | None = None
    gpu_calls: int | None = None
    dry_run: bool = False
    notes: str = ""

    @property
    def bit_exact(self) -> bool | None:
        if self.pixels is not None and self.exact_pixels is not None:
            return self.exact_pixels == self.pixels
        return None

    def to_dict(self) -> dict[str, Any]:
        d = dataclasses.asdict(self)
        d["bit_exact"] = self.bit_exact
        return d


@dataclasses.dataclass(frozen=True)
class RenderG2SceneResult:
    """One Native Render G2 3D probe result (native_render_g2_probe.c or metal_native_render_g2_probe.m)."""

    scene: str
    probe: str = "metal"  # metal | standalone
    mode: str = "optin"  # optin | control | live | dry-run
    status: str = "PASS"
    gpu_ms: float | None = None
    total_pixels: int | None = None
    exact_pixels: int | None = None
    within_tol_pixels: int | None = None
    max_delta: int | None = None
    rt_count: int | None = None
    fence_ok: bool | None = None
    depth_write_ok: bool | None = None
    fail_closed_ok: bool | None = None
    gpu_calls: int | None = None
    dry_run: bool = False
    notes: str = ""

    @property
    def bit_exact(self) -> bool | None:
        if self.total_pixels is not None and self.exact_pixels is not None:
            return self.exact_pixels == self.total_pixels
        return None

    def to_dict(self) -> dict[str, Any]:
        d = dataclasses.asdict(self)
        d["bit_exact"] = self.bit_exact
        return d


@dataclasses.dataclass(frozen=True)
class TessellationSafetyGateReport:
    """Post-PR #128 tessellation hang-fix offline verification + controlled live readiness gate."""

    offline_synth_checks_passed: int | None = None
    offline_synth_checks_total: int | None = None
    offline_wiring_tests_passed: int | None = None
    offline_wiring_tests_total: int | None = None
    spirv_val_passed: bool | None = None
    defects_verified: tuple[str, ...] = ()
    staged_bundle_verified: bool | None = None
    trust_list_verified: bool | None = None
    rollback_verified: bool | None = None
    live_executed: bool = False
    hang_kills_delta: int | None = None
    fault_deltas_clean: bool | None = None
    status: str = "PASS"
    notes: str = ""

    @property
    def offline_ready(self) -> bool:
        synth_ok = (
            self.offline_synth_checks_passed is not None
            and self.offline_synth_checks_total is not None
            and self.offline_synth_checks_total > 0
            and self.offline_synth_checks_passed >= self.offline_synth_checks_total
        )
        wiring_ok = (
            self.offline_wiring_tests_passed is not None
            and self.offline_wiring_tests_total is not None
            and self.offline_wiring_tests_total > 0
            and self.offline_wiring_tests_passed >= self.offline_wiring_tests_total
        )
        return synth_ok and wiring_ok and (self.spirv_val_passed is not False)

    @property
    def controlled_live_ready(self) -> bool:
        return (
            self.offline_ready
            and (self.staged_bundle_verified is True)
            and (self.trust_list_verified is True)
            and (self.rollback_verified is True)
        )

    def to_dict(self) -> dict[str, Any]:
        d = dataclasses.asdict(self)
        d["defects_verified"] = list(self.defects_verified)
        d["offline_ready"] = self.offline_ready
        d["controlled_live_ready"] = self.controlled_live_ready
        return d


@dataclasses.dataclass(frozen=True)
class BenchmarkSnapshot:
    release: str
    source_format: str
    source_label: str
    timestamp_utc: str
    git_commit: str = ""
    hardware: str = "Radeon 780M (gfx1103)"
    macos_version: str = ""
    kext_build: int | None = None
    wave32_interlock: bool | None = None
    backends: tuple[BackendBenchEntry, ...] = ()
    media: tuple[MediaBenchEntry, ...] = ()
    desktop: DesktopSmoothnessMetrics = dataclasses.field(default_factory=DesktopSmoothnessMetrics)
    notes: str = ""
    g1_scenes: tuple[RenderG1SceneResult, ...] = ()
    g1_metal_scenes: tuple[RenderG1MetalSceneResult, ...] = ()
    g2_scenes: tuple[RenderG2SceneResult, ...] = ()
    tess_gate: TessellationSafetyGateReport | None = None
    blit_suite: BlitSuiteReport | None = None
    air_nir: AirNirReport | None = None
    sensors: GpuSensorTelemetry | None = None
    mode: str = "live"

    def to_dict(self) -> dict[str, Any]:
        return {
            "release": self.release,
            "source_format": self.source_format,
            "source_label": self.source_label,
            "timestamp_utc": self.timestamp_utc,
            "git_commit": self.git_commit,
            "hardware": self.hardware,
            "macos_version": self.macos_version,
            "kext_build": self.kext_build,
            "wave32_interlock": self.wave32_interlock,
            "backends": [b.to_dict() for b in self.backends],
            "media": [m.to_dict() for m in self.media],
            "desktop": self.desktop.to_dict(),
            "notes": self.notes,
            "g1_scenes": [g.to_dict() for g in self.g1_scenes],
            "g1_metal_scenes": [g.to_dict() for g in self.g1_metal_scenes],
            "g2_scenes": [g.to_dict() for g in self.g2_scenes],
            "tess_gate": self.tess_gate.to_dict() if self.tess_gate is not None else None,
            "blit_suite": self.blit_suite.to_dict() if self.blit_suite is not None else None,
            "air_nir": self.air_nir.to_dict() if self.air_nir is not None else None,
            "sensors": self.sensors.to_dict() if self.sensors is not None else None,
            "mode": self.mode,
        }


# --------------------------------------------------------------------------- #
# Wave 4-6 Report Parsers, Collectors & Schema Validation
# --------------------------------------------------------------------------- #

def _norm_g1_scene(raw: str) -> str:
    key = raw.strip().lower()
    if key in G1_SCENE_ALIASES:
        return G1_SCENE_ALIASES[key]
    for name in G1_SCENES:
        if name in key:
            return name
    return raw.strip()


def _line_status_token(line: str) -> str:
    cleaned = re.sub(r"fail[-_ ]?closed", "", line, flags=re.IGNORECASE)
    if re.search(r"\bFAIL(?:ED)?\b", cleaned, flags=re.IGNORECASE):
        return "FAIL"
    if re.search(r"\bPASS(?:ED)?\b", cleaned, flags=re.IGNORECASE):
        return "PASS"
    if re.search(r"\bOK\b", cleaned):
        return "PASS"
    if re.search(r"\bMISMATCH\b", cleaned, flags=re.IGNORECASE):
        return "FAIL"
    return "UNKNOWN"


def _re_first_float(pattern: str, text: str, flags: int = re.IGNORECASE) -> float | None:
    m = re.search(pattern, text, flags)
    if not m:
        return None
    for grp in m.groups():
        if grp is not None:
            val = _to_float(grp)
            if val is not None:
                return val
    return None


def _re_first_int(pattern: str, text: str, flags: int = re.IGNORECASE) -> int | None:
    m = re.search(pattern, text, flags)
    if not m:
        return None
    for grp in m.groups():
        if grp is not None:
            val = _to_int(grp)
            if val is not None:
                return val
    return None


def _g1_result_from_dict(item: Mapping[str, Any], *, default_run: int = 1) -> RenderG1SceneResult:
    scene = _norm_g1_scene(str(item.get("scene") or item.get("case") or item.get("name") or ""))
    raw_status = item.get("status")
    passed_raw = item.get("passed") if "passed" in item else item.get("pass")
    if raw_status is None:
        passed_bool = _to_bool(passed_raw)
        raw_status = "FAIL" if passed_bool is False else "PASS"
    fence_raw = item.get("fence_ok") if "fence_ok" in item else item.get("fence")
    fence_ok = _to_bool(fence_raw)
    if fence_ok is None and fence_raw in (1, "1"):
        fence_ok = True
    run_val = _to_int(item.get("run") if "run" in item else item.get("run_index"))
    return RenderG1SceneResult(
        scene=scene,
        tier=str(item.get("tier") or ""),
        run=run_val if run_val is not None else default_run,
        status=str(raw_status or "PASS").upper(),
        gpu_ms=_to_float(item.get("gpu_ms") if "gpu_ms" in item else item.get("gpu")),
        total_pixels=_to_int(item.get("total_pixels") if "total_pixels" in item else item.get("pixels")),
        exact_pixels=_to_int(item.get("exact_pixels") if "exact_pixels" in item else item.get("exact")),
        within_tol_pixels=_to_int(item.get("within_tol_pixels") if "within_tol_pixels" in item else item.get("within_tol")),
        tol_lsb=_to_int(item.get("tol_lsb") if "tol_lsb" in item else item.get("tol")),
        max_delta=_to_int(item.get("max_delta")),
        pad_bytes=_to_int(item.get("pad_bytes") if "pad_bytes" in item else item.get("pad")),
        pad_corruptions=_to_int(
            item.get("pad_corruptions")
            if "pad_corruptions" in item
            else item.get("corruptions", item.get("corrupt"))
        ),
        fence_ok=fence_ok,
        ib_dwords=_to_int(item.get("ib_dwords") if "ib_dwords" in item else item.get("ib")),
        dry_run=bool(_to_bool(item.get("dry_run")) or str(item.get("mode") or "").lower() == "dry-run"),
        notes=str(item.get("notes") or ""),
    )


def _parse_g1_line(line: str, *, default_run: int) -> RenderG1SceneResult | None:
    scene: str | None = None
    bm = re.search(r"\[([^\]]+)\]", line)
    if bm:
        cand = _norm_g1_scene(bm.group(1))
        if cand in G1_SCENES:
            scene = cand
    if scene is None:
        for name in G1_SCENES:
            if name in line:
                scene = name
                break
    if scene is None:
        return None
    if not re.search(r"\d", line):
        return None

    status = _line_status_token(line)
    if scene == "ws-fallback-rejection" and status == "UNKNOWN":
        low = line.lower()
        if "refused" in low or "mask=0x38" in low:
            status = "PASS"
    if status == "UNKNOWN" and ("DRY-RUN" in line.upper() or "LIVE" in line.upper()):
        status = "PASS"

    m_run = re.search(r"(?i)\brun\s*[=:#]?\s*(\d+)\b", line)
    run = int(m_run.group(1)) if m_run else default_run

    fence_ok: bool | None = None
    fm = re.search(r"(?i)\bfence\s*=\s*([A-Za-z0-9]+)", line)
    if fm:
        fv = fm.group(1).lower()
        if fv in ("ok", "pass", "1", "true", "yes"):
            fence_ok = True
        elif fv in ("mismatch", "fail", "0", "false", "no"):
            fence_ok = False

    tol = _re_first_int(r"within_tol\s*=\s*\d+\s*\(tol\s*=\s*(\d+)\)", line)
    if tol is None:
        tol = _re_first_int(r"\btol(?:_lsb)?\s*=\s*(\d+)", line)
    pad_bytes = _re_first_int(r"\bpad\s*=\s*(\d+)B", line)
    pad_corruptions = _re_first_int(r"\(corrupt\s*=\s*(\d+)\)", line)
    if pad_corruptions is None:
        pad_corruptions = _re_first_int(r"\bpad_corruptions\s*=\s*(\d+)", line)

    return RenderG1SceneResult(
        scene=scene,
        tier=str(re.search(r"\btier\s*=\s*([A-Za-z0-9_.-]+)", line).group(1)) if re.search(r"\btier\s*=\s*([A-Za-z0-9_.-]+)", line) else "",
        run=run,
        status=status,
        gpu_ms=_re_first_float(r"\bgpu\s*=\s*([0-9]+(?:\.[0-9]+)?)\s*ms", line),
        total_pixels=_re_first_int(r"\bpixels\s*=\s*(\d+)", line),
        exact_pixels=_re_first_int(r"\bexact\s*=\s*(\d+)", line),
        within_tol_pixels=_re_first_int(r"\bwithin_tol\s*=\s*(\d+)", line),
        tol_lsb=tol,
        max_delta=_re_first_int(r"\bmax_delta\s*=\s*(\d+)", line),
        pad_bytes=pad_bytes,
        pad_corruptions=pad_corruptions,
        fence_ok=fence_ok,
        ib_dwords=_re_first_int(r"\bib\s*=\s*(\d+)dw", line),
        dry_run=("DRY-RUN" in line.upper() or "DRY_RUN" in line.upper()),
        notes="",
    )


def parse_g1_report_text(text: str, *, source_label: str = "") -> list[RenderG1SceneResult]:
    """Parse native_render_g1_probe stdout or a G1-LIVE-REPORT-V*.txt report."""
    results: list[RenderG1SceneResult] = []
    run_hint: int | None = None
    seen: dict[str, int] = {}
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        has_scene = any(name in line for name in G1_SCENES)
        m_block = re.match(r"(?i)^(?:#+\s*|[-*]\s*)?(?:run|pass)\s*[:#]?\s*(\d+)\b", line)
        if m_block and not has_scene:
            run_hint = int(m_block.group(1))
            continue
        if not has_scene:
            continue
        res = _parse_g1_line(line, default_run=(run_hint or (seen.get(_norm_g1_scene(line), 0) + 1)))
        if res is None:
            continue
        if not re.search(r"(?i)\brun\s*[=:#]?\s*\d+", line):
            seen[res.scene] = seen.get(res.scene, 0) + 1
            res = dataclasses.replace(res, run=(run_hint if run_hint is not None else seen[res.scene]))
        if source_label:
            res = dataclasses.replace(res, notes=(res.notes + " " if res.notes else "") + f"source={source_label}")
        results.append(res)
    results.sort(key=lambda r: (G1_SCENES.index(r.scene) if r.scene in G1_SCENES else 99, r.scene, r.run))
    return results


def _flatten_g1_json(obj: Any, results: list[RenderG1SceneResult], default_run: int = 1) -> None:
    if isinstance(obj, list):
        for item in obj:
            _flatten_g1_json(item, results, default_run=default_run)
        return
    if not isinstance(obj, Mapping):
        return
    scene_val = obj.get("scene") or obj.get("case") or obj.get("name")
    if isinstance(scene_val, str) and _norm_g1_scene(scene_val) in G1_SCENES:
        base = dict(obj)
        runs = obj.get("runs")
        if isinstance(runs, list):
            for idx, sub in enumerate(runs, start=1):
                if isinstance(sub, Mapping):
                    merged = dict(base)
                    merged.pop("runs", None)
                    merged.update(sub)
                    if "run" not in merged:
                        merged["run"] = idx
                    results.append(_g1_result_from_dict(merged))
                else:
                    results.append(_g1_result_from_dict(base, default_run=idx))
        else:
            results.append(_g1_result_from_dict(base, default_run=default_run))
        return
    for key in ("runs", "scenes", "g1_scenes", "results"):
        sub = obj.get(key)
        if isinstance(sub, list):
            for idx, item in enumerate(sub, start=1):
                if isinstance(item, Mapping) and isinstance(item.get("scenes"), list):
                    run_no = _to_int(item.get("run")) or idx
                    for sc in item["scenes"]:
                        if isinstance(sc, Mapping):
                            merged = dict(sc)
                            merged.setdefault("run", run_no)
                            _flatten_g1_json(merged, results, default_run=run_no)
                else:
                    _flatten_g1_json(item, results, default_run=idx)
        elif isinstance(sub, Mapping):
            _flatten_g1_json(sub, results, default_run=default_run)


def parse_g1_report_file(path: str | pathlib.Path) -> list[RenderG1SceneResult]:
    p = pathlib.Path(path)
    text = p.read_text(encoding="utf-8")
    stripped = text.lstrip()
    if stripped.startswith(("{", "[")):
        try:
            obj = json.loads(text)
        except json.JSONDecodeError:
            obj = None
        if obj is not None:
            results: list[RenderG1SceneResult] = []
            _flatten_g1_json(obj, results)
            if results:
                results.sort(key=lambda r: (G1_SCENES.index(r.scene) if r.scene in G1_SCENES else 99, r.scene, r.run))
                return results
    return parse_g1_report_text(text, source_label=p.name)


def summarize_g1_runs(results: Sequence[RenderG1SceneResult]) -> list[RenderG1Summary]:
    by_scene: dict[str, list[RenderG1SceneResult]] = {}
    for r in results:
        by_scene.setdefault(_norm_g1_scene(r.scene), []).append(r)
    order = [s for s in G1_SCENES if s in by_scene] + sorted(s for s in by_scene if s not in G1_SCENES)
    summaries: list[RenderG1Summary] = []
    for scene in order:
        runs = sorted(by_scene[scene], key=lambda x: (x.run, x.status))
        durs = sorted(r.gpu_ms for r in runs if r.gpu_ms is not None)
        median: float | None = None
        if durs:
            mid = len(durs) // 2
            median = durs[mid] if len(durs) % 2 == 1 else (durs[mid - 1] + durs[mid]) / 2.0
        spread_pct: float | None = None
        if durs and median is not None and median > 0 and len(durs) >= 2:
            spread_pct = round(((durs[-1] - durs[0]) / median) * 100.0, 2)
        elif durs:
            spread_pct = 0.0

        statuses = [r.status.upper() for r in runs]
        status = "PASS" if all(s == "PASS" for s in statuses) else ("FAIL" if "FAIL" in statuses else statuses[-1])
        exact_vals = [r.exact_pixels for r in runs if r.exact_pixels is not None]
        within_vals = [r.within_tol_pixels for r in runs if r.within_tol_pixels is not None]
        maxd_vals = [r.max_delta for r in runs if r.max_delta is not None]
        pad_bytes_vals = [r.pad_bytes for r in runs if r.pad_bytes is not None]
        pad_cor_vals = [r.pad_corruptions for r in runs if r.pad_corruptions is not None]
        fences = [r.fence_ok for r in runs if r.fence_ok is not None]
        fence_ok = False if any(f is False for f in fences) else (True if fences else None)
        total_pixels = next((r.total_pixels for r in runs if r.total_pixels is not None), None)
        tol_lsb = next((r.tol_lsb for r in runs if r.tol_lsb is not None), None)

        parity_ok = True
        for r in runs:
            if r.pad_corruptions not in (None, 0):
                parity_ok = False
            if r.fence_ok is False:
                parity_ok = False
            if r.within_tol_pixels is not None and r.total_pixels is not None:
                if r.within_tol_pixels != r.total_pixels:
                    parity_ok = False
            elif r.exact_pixels is not None and r.total_pixels is not None:
                if r.exact_pixels != r.total_pixels:
                    parity_ok = False
        repeatable: bool | None
        if len(runs) < 2:
            repeatable = None
        else:
            repeatable = parity_ok and status == "PASS"

        summaries.append(
            RenderG1Summary(
                scene=scene,
                runs=len(runs),
                status=status,
                gpu_ms_median=round(median, 3) if median is not None else None,
                gpu_ms_min=round(min(durs), 3) if durs else None,
                gpu_ms_max=round(max(durs), 3) if durs else None,
                gpu_ms_spread_pct=spread_pct,
                total_pixels=total_pixels,
                exact_pixels=min(exact_vals) if exact_vals else None,
                within_tol_pixels=min(within_vals) if within_vals else None,
                tol_lsb=tol_lsb,
                max_delta=max(maxd_vals) if maxd_vals else None,
                pad_bytes=pad_bytes_vals[0] if pad_bytes_vals else None,
                pad_corruptions=sum(pad_cor_vals) if pad_cor_vals else None,
                fence_ok=fence_ok,
                repeatable=repeatable,
                tier=next((r.tier for r in runs if r.tier), ""),
                dry_run=all(r.dry_run for r in runs) if runs else False,
                notes=" | ".join(sorted({r.notes for r in runs if r.notes})),
            )
        )
    return summaries


def _blit_report_from_dict(raw: Mapping[str, Any]) -> BlitSuiteReport:
    case_map: dict[str, bool | None] = {}
    cases_raw = raw.get("cases") if "cases" in raw else raw.get("tests")
    if isinstance(cases_raw, Mapping):
        for k, v in cases_raw.items():
            case_map[str(k)] = _to_bool(v)
    elif isinstance(cases_raw, list):
        for item in cases_raw:
            if isinstance(item, Mapping):
                nm = str(item.get("name") or item.get("case") or item.get("test") or "")
                if nm:
                    case_map[nm] = _to_bool(item.get("passed") if "passed" in item else item.get("pass"))
            elif isinstance(item, str):
                case_map[item] = True
    for canonical in BLIT_SUITE_CASES:
        for alias in (canonical, canonical.replace("_", "-"), canonical.replace("_", " ")):
            if alias in raw and canonical not in case_map:
                case_map[canonical] = _to_bool(raw.get(alias))
    for k, v in raw.items():
        if k in ("blit_compute_blit", "fallback_unaligned_fill") and k not in case_map:
            case_map[k] = _to_bool(v)
    if "tests_passed" in raw and not case_map:
        count = _to_int(raw.get("tests_passed")) or 0
        for idx, name in enumerate(BLIT_SUITE_CASES):
            case_map[name] = idx < count
    ordered = [BlitCaseResult(name=n, passed=case_map.get(n)) for n in BLIT_SUITE_CASES]
    for extra in sorted(k for k in case_map if k not in BLIT_SUITE_CASES):
        ordered.append(BlitCaseResult(name=extra, passed=case_map[extra]))
    tests_total = _to_int(raw.get("tests_total")) or 7
    return BlitSuiteReport(
        tests_total=tests_total,
        cases=tuple(ordered),
        native_latency_ms=_to_float(raw.get("native_latency_ms") if "native_latency_ms" in raw else raw.get("native_ms")),
        radv_latency_ms=_to_float(raw.get("radv_latency_ms") if "radv_latency_ms" in raw else raw.get("radv_ms")),
        throughput_mib_s=_to_float(raw.get("throughput_mib_s") if "throughput_mib_s" in raw else raw.get("throughput")),
        status=str(raw.get("status") or "PASS").upper(),
        notes=str(raw.get("notes") or ""),
    )


def parse_blit_report_text(text: str, *, source_label: str = "") -> BlitSuiteReport:
    case_map: dict[str, bool | None] = {}
    all_pass = False
    status = "PASS"
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        low = line.lower()
        m_multi = re.search(r"\b(PASS|FAIL)\s+tests?\s+([0-9/]+)\s*:", line, flags=re.IGNORECASE)
        if m_multi:
            passed = m_multi.group(1).upper() == "PASS"
            for num in m_multi.group(2).split("/"):
                mapping = {
                    "1": ["copy_from_buffer"],
                    "2": ["fill_buffer"],
                    "3": ["buffer_to_2d_texture"],
                    "4": ["2d_texture_to_2d_texture"],
                    "5": ["2d_texture_to_buffer"],
                    "6": ["blit_compute_blit"],
                    "7": ["fallback_unaligned_fill"],
                }.get(num.strip(), [])
                for nm in mapping:
                    case_map[nm] = passed
            continue
        m_single = re.search(r"\b(PASS|FAIL)\s+tests?\s+(\d+)\s*:", line, flags=re.IGNORECASE)
        if m_single:
            passed = m_single.group(1).upper() == "PASS"
            mapping = {
                "1": ["copy_from_buffer"],
                "2": ["fill_buffer"],
                "3": ["buffer_to_2d_texture"],
                "4": ["2d_texture_to_2d_texture"],
                "5": ["2d_texture_to_buffer"],
                "6": ["blit_compute_blit"],
                "7": ["fallback_unaligned_fill"],
            }.get(m_single.group(2), [])
            for nm in mapping:
                case_map[nm] = passed
            continue
        for canonical in BLIT_SUITE_CASES:
            if canonical in low or canonical.replace("_", "-") in low:
                st = _line_status_token(line)
                if st == "FAIL":
                    case_map[canonical] = False
                elif st == "PASS":
                    case_map[canonical] = True
        if "blit_compute_blit_single_cb" in low:
            case_map["blit_compute_blit_single_cb"] = True
        if "fallback_tiled_tex" in low:
            case_map["fallback_tiled_tex"] = True
        if re.search(r"native_blit_metal_e2e:\s*ALL\s+PASS", line, flags=re.IGNORECASE) or re.search(
            r"^\s*RESULT:\s*PASS", line, flags=re.IGNORECASE
        ):
            all_pass = True
        if re.search(r"\bRESULT:\s*FAIL\b", line, flags=re.IGNORECASE):
            status = "FAIL"
        if "MISMATCH [" in line:
            for name in BLIT_SUITE_CASES:
                if name in low:
                    case_map[name] = False
            status = "FAIL"

    if all_pass:
        for canonical in BLIT_SUITE_CASES:
            case_map.setdefault(canonical, True)
        for canonical in BLIT_SUITE_CASES:
            if case_map.get(canonical) is None:
                case_map[canonical] = True

    ordered = [BlitCaseResult(name=n, passed=case_map.get(n)) for n in BLIT_SUITE_CASES]
    for extra in sorted(k for k in case_map if k not in BLIT_SUITE_CASES):
        ordered.append(BlitCaseResult(name=extra, passed=case_map[extra]))

    native_ms = _re_first_float(r"\bnative(?:_latency)?(?:_ms)?\s*[=:]\s*([0-9]+(?:\.[0-9]+)?)\s*ms", text)
    if native_ms is None:
        native_ms = _re_first_float(r"\bnative\s+([0-9]+(?:\.[0-9]+)?)\s*ms", text)
    radv_ms = _re_first_float(r"\bradv(?:_latency)?(?:_ms)?\s*[=:]\s*([0-9]+(?:\.[0-9]+)?)\s*ms", text)
    if radv_ms is None:
        radv_ms = _re_first_float(r"\bradv\s+([0-9]+(?:\.[0-9]+)?)\s*ms", text)
    throughput = _re_first_float(r"\bthroughput(?:_mib_s)?\s*[=:]\s*([0-9]+(?:\.[0-9]+)?)", text)
    if throughput is None:
        throughput = _re_first_float(r"\b([0-9]+(?:\.[0-9]+)?)\s*MiB/s", text)
    if status == "PASS" and any(c.passed is False for c in ordered):
        status = "FAIL"
    return BlitSuiteReport(
        tests_total=7,
        cases=tuple(ordered),
        native_latency_ms=native_ms,
        radv_latency_ms=radv_ms,
        throughput_mib_s=throughput,
        status=status,
        notes=f"source={source_label}" if source_label else "",
    )


def parse_blit_report_file(path: str | pathlib.Path) -> BlitSuiteReport:
    p = pathlib.Path(path)
    text = p.read_text(encoding="utf-8")
    stripped = text.lstrip()
    if stripped.startswith(("{", "[")):
        try:
            obj = json.loads(text)
        except json.JSONDecodeError:
            obj = None
        if isinstance(obj, Mapping):
            return _blit_report_from_dict(obj)
    return parse_blit_report_text(text, source_label=p.name)


def _air_nir_from_dict(raw: Mapping[str, Any]) -> AirNirReport:
    def _int_any(*keys: str) -> int | None:
        for k in keys:
            if k in raw:
                v = _to_int(raw.get(k))
                if v is not None:
                    return v
        return None

    def _float_any(*keys: str) -> float | None:
        for k in keys:
            if k in raw:
                v = _to_float(raw.get(k))
                if v is not None:
                    return v
        return None

    probe_raw = raw.get("tex_probe") or raw.get("metal_air_tex_probe") or raw.get("kernels") or ()
    probe_items: list[AirNirTexKernelResult] = []
    if isinstance(probe_raw, Mapping):
        for nm, val in probe_raw.items():
            if isinstance(val, Mapping):
                probe_items.append(
                    AirNirTexKernelResult(
                        kernel=str(val.get("kernel") or nm),
                        native_ms=_to_float(val.get("native_ms") if "native_ms" in val else val.get("native")),
                        radv_ms=_to_float(val.get("radv_ms") if "radv_ms" in val else val.get("radv")),
                        bit_exact=_to_bool(val.get("bit_exact") if "bit_exact" in val else val.get("exact")),
                        status=str(val.get("status") or "PASS").upper(),
                        notes=str(val.get("notes") or ""),
                    )
                )
            else:
                probe_items.append(AirNirTexKernelResult(kernel=str(nm), status=str(val or "PASS")))
    elif isinstance(probe_raw, list):
        for item in probe_raw:
            if isinstance(item, AirNirTexKernelResult):
                probe_items.append(item)
            elif isinstance(item, Mapping):
                probe_items.append(
                    AirNirTexKernelResult(
                        kernel=str(item.get("kernel") or item.get("name") or ""),
                        native_ms=_to_float(item.get("native_ms") if "native_ms" in item else item.get("native")),
                        radv_ms=_to_float(item.get("radv_ms") if "radv_ms" in item else item.get("radv")),
                        bit_exact=_to_bool(item.get("bit_exact") if "bit_exact" in item else item.get("exact")),
                        status=str(item.get("status") or "PASS").upper(),
                        notes=str(item.get("notes") or ""),
                    )
                )

    tex_opt = _to_bool(raw.get("tex_opt_in_enabled") if "tex_opt_in_enabled" in raw else raw.get("tex_opt_in"))
    if tex_opt is None:
        tex_opt = _to_bool(raw.get("tex_enabled"))
    return AirNirReport(
        radv_compute_ms=_float_any("radv_compute_ms", "compute_radv_ms", "radv_latency_ms"),
        native_compute_ms=_float_any("native_compute_ms", "compute_native_ms", "native_latency_ms"),
        native_air_nir_ms=_float_any("native_air_nir_ms", "air_nir_ms"),
        air_nir_attempts=_int_any("air_nir_attempts", "attempts"),
        air_nir_hits=_int_any("air_nir_hits", "hits"),
        air_nir_fallbacks=_int_any("air_nir_fallbacks", "fallbacks"),
        compile_failures=_int_any("compile_failures"),
        crashes=_int_any("crashes"),
        pure_buffer_covered=_int_any("pure_buffer_covered", "pure_buffer_self_contained_covered"),
        pure_buffer_total=_int_any("pure_buffer_total", "pure_buffer_self_contained_total"),
        pure_buffer_overall_covered=_int_any("pure_buffer_overall_covered"),
        pure_buffer_overall_total=_int_any("pure_buffer_overall_total"),
        tex_opt_in_enabled=tex_opt,
        tex_covered=_int_any("tex_covered"),
        tex_total=_int_any("tex_total"),
        tex_pre_phase10_covered=_int_any("tex_pre_phase10_covered"),
        tex_probe=tuple(probe_items),
        status=str(raw.get("status") or "PASS").upper(),
        notes=str(raw.get("notes") or ""),
    )


def parse_air_nir_report_text(text: str, *, source_label: str = "") -> AirNirReport:
    attempts = _re_first_int(r"\b(?:air_nir_)?attempts\s*=\s*(\d+)", text)
    hits = _re_first_int(r"\b(?:air_nir_)?hits\s*=\s*(\d+)", text)
    fallbacks = _re_first_int(r"\b(?:air_nir_)?fallbacks\s*=\s*(\d+)", text)
    m_log = re.search(r"air_hits\s*=\s*(\d+)\s+air_fallbacks\s*=\s*(\d+)", text)
    if m_log:
        if hits is None:
            hits = int(m_log.group(1))
        if fallbacks is None:
            fallbacks = int(m_log.group(2))
        if attempts is None:
            attempts = hits + fallbacks
    if attempts is None and hits is not None and fallbacks is not None:
        attempts = hits + fallbacks

    compile_failures = _re_first_int(r"compile_failures\s*=\s*(\d+)", text)
    crashes = _re_first_int(r"crashes\s*=\s*(\d+)", text)
    if crashes is None:
        crashes = _re_first_int(r"\b(\d+)\s+crashes?\b", text)

    pure_covered = pure_total = None
    overall_covered = overall_total = None
    tex_covered = tex_total = None
    pure_2d_covered = pure_2d_total = None
    graphics_covered = graphics_total = None
    for line in text.splitlines():
        low = line.lower()
        pairs = re.findall(r"([0-9][0-9,]*)\s*/\s*([0-9][0-9,]*)", line)
        if not pairs:
            continue
        for a, b in pairs:
            av = int(a.replace(",", ""))
            bv = int(b.replace(",", ""))
            if bv == 0:
                continue
            if "graphics" in low and ("vs" in low or "ps" in low or bv == 113):
                graphics_covered, graphics_total = av, bv
            elif ("pure-2d" in low or "pure_2d" in low) and bv >= 100:
                pure_2d_covered, pure_2d_total = av, bv
            elif "tex" in low or "texture" in low:
                if "tex_copy" in low or "tex_sample" in low:
                    continue
                if bv >= 100:
                    tex_covered, tex_total = av, bv
            elif "overall" in low or bv == 1196:
                overall_covered, overall_total = av, bv
            elif "self_contained" in low or "self-contained" in low or "pure" in low or bv == 900:
                pure_covered, pure_total = av, bv
    if pure_covered is None:
        m_pb = re.search(r"pure_buffer_covered\s*=\s*(\d+)\s*/\s*(\d+)", text)
        if m_pb:
            pure_covered, pure_total = int(m_pb.group(1)), int(m_pb.group(2))
    if overall_covered is None:
        m_ov = re.search(r"pure_buffer_overall_covered\s*=\s*(\d+)\s*/\s*(\d+)", text)
        if m_ov:
            overall_covered, overall_total = int(m_ov.group(1)), int(m_ov.group(2))
    if tex_covered is None:
        m_tx = re.search(r"tex_coverage\s*=\s*(\d+)\s*/\s*(\d+)", text)
        if m_tx:
            tex_covered, tex_total = int(m_tx.group(1)), int(m_tx.group(2))

    tex_opt: bool | None = None
    if re.search(r"NVMTL_AIR_COMPILER_TEX\s*=\s*1\b", text) or re.search(r"tex_opt_in_enabled\s*=\s*(?:true|1)\b", text, re.I):
        tex_opt = True
    elif re.search(r"NVMTL_AIR_COMPILER_TEX\s*=\s*0\b", text) or re.search(r"tex_opt_in_enabled\s*=\s*(?:false|0)\b", text, re.I):
        tex_opt = False

    radv_ms = _re_first_float(r"\bradv_compute_ms\s*=\s*([0-9]+(?:\.[0-9]+)?)", text)
    native_ms = _re_first_float(r"\bnative_compute_ms\s*=\s*([0-9]+(?:\.[0-9]+)?)", text)
    air_ms = _re_first_float(r"\bnative_air_nir_ms\s*=\s*([0-9]+(?:\.[0-9]+)?)", text)

    # Metal E2E median lines: fall back when explicit metrics are absent.
    m_vec = re.search(
        r"\bvecadd_f32\s*:\s*\d+\s+submissions,\s*median\s+([0-9]+(?:\.[0-9]+)?)\s*ms", text
    )
    if m_vec:
        val = _to_float(m_vec.group(1))
        if val is not None:
            if re.search(r"NVMTL_COMPUTE_BACKEND\s*=\s*native\b", text) and re.search(
                r"NVMTL_AIR_COMPILER\s*=\s*nir\b", text
            ):
                air_ms = air_ms if air_ms is not None else val
            elif re.search(r"NVMTL_COMPUTE_BACKEND\s*=\s*native\b", text):
                native_ms = native_ms if native_ms is not None else val
            elif re.search(r"NVMTL_COMPUTE_BACKEND\s*=\s*radv\b", text):
                radv_ms = radv_ms if radv_ms is not None else val

    tex_probe: list[AirNirTexKernelResult] = []
    for kernel in ("tex_copy_f32", "tex_sample_f32"):
        for raw_line in text.splitlines():
            if kernel not in raw_line:
                continue
            n_ms = _re_first_float(
                r"\bnative(?:_ms)?\s*[=:]\s*([0-9]+(?:\.[0-9]+)?)\s*ms|\bnative\s+([0-9]+(?:\.[0-9]+)?)\s*ms",
                raw_line,
            )
            if n_ms is None:
                m_alt = re.search(r"\bnative\s+([0-9]+(?:\.[0-9]+)?)\s*ms", raw_line, re.I)
                n_ms = _to_float(m_alt.group(1)) if m_alt else None
            r_ms = _re_first_float(
                r"\bradv(?:_ms)?\s*[=:]\s*([0-9]+(?:\.[0-9]+)?)\s*ms|\bradv\s+([0-9]+(?:\.[0-9]+)?)\s*ms",
                raw_line,
            )
            be = _to_bool(re.search(r"bit[_ ]?exact\s*[=:]\s*([A-Za-z0-9]+)", raw_line).group(1)) if re.search(
                r"bit[_ ]?exact\s*[=:]\s*([A-Za-z0-9]+)", raw_line
            ) else None
            # Also parse tools/metal_air_tex_probe.m live format:
            #   kernel tex_copy_f32: PASS pixels=4096 exact=4096/4096 max_delta=0.000000 tolerance=0.000000 elapsed_ms=0.310 gpu_calls=1
            m_probe = re.search(
                rf"kernel\s+{re.escape(kernel)}\s*:\s*(PASS|FAIL)\b(.*)",
                raw_line,
                flags=re.IGNORECASE,
            )
            if m_probe:
                rest = m_probe.group(2)
                elapsed = _re_first_float(r"\belapsed_ms\s*=\s*([0-9]+(?:\.[0-9]+)?)", rest)
                m_ex = re.search(r"\bexact\s*=\s*(\d+)\s*/\s*(\d+)", rest)
                if be is None and m_ex:
                    be = int(m_ex.group(1)) == int(m_ex.group(2))
                if n_ms is None and r_ms is None and elapsed is not None:
                    if tex_opt is False:
                        r_ms = elapsed
                    else:
                        n_ms = elapsed
                st_tok = m_probe.group(1).upper()
                max_d = _re_first_float(r"\bmax_delta\s*=\s*([0-9]+(?:\.[0-9]+)?)", rest)
                note = f"max_delta={max_d:.6f}" if max_d is not None else ""
                tex_probe.append(
                    AirNirTexKernelResult(
                        kernel=kernel,
                        native_ms=n_ms,
                        radv_ms=r_ms,
                        bit_exact=be,
                        status=st_tok,
                        notes=note,
                    )
                )
                break
            if n_ms is None and r_ms is None:
                continue
            tex_probe.append(
                AirNirTexKernelResult(
                    kernel=kernel,
                    native_ms=n_ms,
                    radv_ms=r_ms,
                    bit_exact=be,
                    status=_line_status_token(raw_line) if _line_status_token(raw_line) != "UNKNOWN" else "PASS",
                )
            )
            break

    status = "FAIL" if re.search(r"RESULT:\s*FAIL|^\s*FAIL\b|kernel\s+\w+\s*:\s*FAIL\b|metal_air_tex_probe:\s*FAIL\b", text, flags=re.MULTILINE) else "PASS"
    note_parts: list[str] = []
    if source_label:
        note_parts.append(f"source={source_label}")
    if pure_2d_covered is not None and pure_2d_total:
        note_parts.append(f"pure_2d={pure_2d_covered}/{pure_2d_total}")
    if graphics_covered is not None and graphics_total:
        note_parts.append(f"graphics={graphics_covered}/{graphics_total}")
    return AirNirReport(
        radv_compute_ms=radv_ms,
        native_compute_ms=native_ms,
        native_air_nir_ms=air_ms,
        air_nir_attempts=attempts,
        air_nir_hits=hits,
        air_nir_fallbacks=fallbacks,
        compile_failures=compile_failures,
        crashes=crashes,
        pure_buffer_covered=pure_covered,
        pure_buffer_total=pure_total,
        pure_buffer_overall_covered=overall_covered,
        pure_buffer_overall_total=overall_total,
        tex_opt_in_enabled=tex_opt,
        tex_covered=tex_covered,
        tex_total=tex_total,
        tex_probe=tuple(tex_probe),
        status=status,
        notes="; ".join(note_parts),
    )


def parse_air_nir_report_file(path: str | pathlib.Path) -> AirNirReport:
    p = pathlib.Path(path)
    text = p.read_text(encoding="utf-8")
    stripped = text.lstrip()
    if stripped.startswith(("{", "[")):
        try:
            obj = json.loads(text)
        except json.JSONDecodeError:
            obj = None
        if isinstance(obj, Mapping):
            return _air_nir_from_dict(obj)
    return parse_air_nir_report_text(text, source_label=p.name)


def _vcn_workload_slug(codec: str, resolution: str) -> str:
    c = codec.lower()
    r = resolution.lower()
    if "h.264" in c or "h264" in c or "avc" in c:
        stem = "h264"
    elif "main10" in c or "main 10" in c or "p010" in c:
        stem = "hevc_main10"
    elif "hevc" in c:
        stem = "hevc_8bit"
    elif "av1" in c:
        stem = "av1"
    elif "vp9" in c:
        stem = "vp9"
    else:
        stem = re.sub(r"[^a-z0-9]+", "_", c).strip("_") or "decode"
    if "4k" in r or "2160" in r or "3840" in r:
        return f"vcn_4k_{stem}"
    if "1080" in r:
        return f"vcn_{stem}_1080p"
    return f"vcn_{stem}"


def _vcn_entry_from_dict(item: Mapping[str, Any], defaults: Mapping[str, Any] | None = None) -> MediaBenchEntry:
    d = dict(defaults or {})
    d.update(item)
    codec = str(d.get("codec") or "HEVC Main10")
    resolution = str(d.get("resolution") or ("4K" if "4k" in str(d.get("workload") or "").lower() else "1080p"))
    workload = str(d.get("workload") or d.get("name") or _vcn_workload_slug(codec, resolution))
    fps = _to_float(d.get("decode_fps") if "decode_fps" in d else d.get("fps"))
    decode_ms = _to_float(d.get("decode_ms") if "decode_ms" in d else d.get("ms"))
    if decode_ms is None and fps is not None and fps > 0:
        decode_ms = round(1000.0 / fps, 3)
    return MediaBenchEntry(
        workload=workload,
        codec=codec,
        resolution=resolution,
        decode_fps=fps,
        cpu_pct_hw=_to_float(d.get("cpu_pct_hw")),
        cpu_pct_sw=_to_float(d.get("cpu_pct_sw")),
        cpu_reduction_pct=_to_float(d.get("cpu_reduction_pct")),
        stapm_watts=_to_float(d.get("stapm_watts")),
        gfx_temp_c=_to_float(d.get("gfx_temp_c")),
        soc_temp_c=_to_float(d.get("soc_temp_c")),
        cpu_temp_c=_to_float(d.get("cpu_temp_c")),
        vcn_decodes_delta=_to_int(d.get("vcn_decodes_delta") if "vcn_decodes_delta" in d else d.get("decodes_delta")),
        bit_exact=_to_bool(d.get("bit_exact")),
        status=str(d.get("status") or "PASS").upper(),
        notes=str(d.get("notes") or ""),
        decode_ms=decode_ms,
        pixel_format=str(d.get("pixel_format") or ""),
        refs=_to_int(d.get("refs")),
        gpuvm_enabled=_to_bool(d.get("gpuvm_enabled") if "gpuvm_enabled" in d else d.get("gpuvm")),
        vcn_errors_delta=_to_int(d.get("vcn_errors_delta") if "vcn_errors_delta" in d else d.get("errors_delta")),
        vcn_resets_delta=_to_int(d.get("vcn_resets_delta") if "vcn_resets_delta" in d else d.get("resets_delta")),
        bo_drain=_to_int(d.get("bo_drain")),
    )


def parse_vcn_report_text(text: str, *, source_label: str = "") -> tuple[list[MediaBenchEntry], dict[str, Any]]:
    meta: dict[str, Any] = {}
    m_ctr = re.search(
        r"decodes\s+(-?\d+)\s*->\s*(-?\d+).*?encodes\s+(-?\d+)\s*->\s*(-?\d+).*?"
        r"errors\s+(-?\d+)\s*->\s*(-?\d+).*?resets\s+(-?\d+)\s*->\s*(-?\d+)",
        text,
        flags=re.IGNORECASE | re.DOTALL,
    )
    if m_ctr:
        dec0, dec1, _, _, err0, err1, rst0, rst1 = (int(m_ctr.group(i)) for i in range(1, 9))
        meta.update(
            {
                "decodes_before": dec0,
                "decodes_after": dec1,
                "decodes_delta": dec1 - dec0,
                "errors_before": err0,
                "errors_after": err1,
                "errors_delta": err1 - err0,
                "resets_before": rst0,
                "resets_after": rst1,
                "resets_delta": rst1 - rst0,
            }
        )
    for key in ("decodes_delta", "errors_delta", "resets_delta", "bo_drain"):
        val = _re_first_int(rf"\b{key}\s*=\s*(-?\d+)", text)
        if val is not None:
            meta[key] = val
    gpuvm = _re_first_int(r"\bgpuvm(?:_enabled)?\s*=\s*(\d+|true|false)", text)
    if gpuvm is None:
        gm = re.search(r"\bgpuvm(?:_enabled)?\s*=\s*(true|false)", text, re.I)
        if gm:
            meta["gpuvm_enabled"] = gm.group(1).lower() == "true"
    else:
        meta["gpuvm_enabled"] = gpuvm == 1

    entries: list[MediaBenchEntry] = []
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        low = line.lower()
        if line.startswith("#") or line.startswith("//"):
            continue
        if "live counters" in low or "decodes " in low and "->" in low:
            continue
        codec = ""
        if "h.264" in low or "h264" in low or "avc" in low:
            codec = "H.264"
        elif "hevc" in low:
            if "main10" in low or "main 10" in low or "p010" in low:
                codec = "HEVC Main10"
            else:
                codec = "HEVC 8-bit"
        elif "av1" in low:
            codec = "AV1 10-bit" if ("10-bit" in low or "10bit" in low or "p010" in low) else "AV1 8-bit"
        elif "vp9" in low:
            codec = "VP9"
        if not codec:
            continue
        res = "4K" if ("4k" in low or "3840" in low or "2160" in low) else ("1080p" if ("1080" in low or "1920" in low) else "")
        if not res:
            continue
        has_metric = bool(
            re.search(
                r"\d\s*fps|\bfps\s*=|\d\s*ms|\bms\s*=|\brefs?\s*=|\bdecodes|\bbo_drain|\bbit_exact|gpuvm=[01]|\|",
                low,
            )
        )
        if not has_metric:
            continue
        fps = _re_first_float(r"(?:decode_)?fps\s*=\s*([0-9]+(?:\.[0-9]+)?)", line)
        if fps is None:
            fps = _re_first_float(r"\b([0-9]+(?:\.[0-9]+)?)\s*fps\b", line)
        ms = _re_first_float(r"(?:decode_)?ms\s*=\s*([0-9]+(?:\.[0-9]+)?)", line)
        if ms is None:
            ms = _re_first_float(r"\b([0-9]+(?:\.[0-9]+)?)\s*ms\b", line)
        refs = _re_first_int(r"\brefs?\s*=\s*(\d+)", line)
        fmt = "P010" if "p010" in low else ("NV12" if "nv12" in low else "")
        item = {
            "codec": codec,
            "resolution": res,
            "decode_fps": fps,
            "decode_ms": ms,
            "refs": refs,
            "pixel_format": fmt,
            "cpu_pct_hw": _re_first_float(r"\bcpu(?:_pct)?_hw\s*=\s*([0-9]+(?:\.[0-9]+)?)", line),
            "cpu_pct_sw": _re_first_float(r"\bcpu(?:_pct)?_sw\s*=\s*([0-9]+(?:\.[0-9]+)?)", line),
            "stapm_watts": _re_first_float(r"\bstapm(?:_watts)?\s*=\s*([0-9]+(?:\.[0-9]+)?)", line),
            "gfx_temp_c": _re_first_float(r"\bgfx_temp(?:_c)?\s*=\s*([0-9]+(?:\.[0-9]+)?)", line),
            "soc_temp_c": _re_first_float(r"\bsoc_temp(?:_c)?\s*=\s*([0-9]+(?:\.[0-9]+)?)", line),
            "cpu_temp_c": _re_first_float(r"\bcpu_temp(?:_c)?\s*=\s*([0-9]+(?:\.[0-9]+)?)", line),
            "decodes_delta": _re_first_int(r"\bdecodes(?:_delta)?\s*=\s*(\d+)", line),
            "errors_delta": _re_first_int(r"\berrors(?:_delta)?\s*=\s*(\d+)", line),
            "resets_delta": _re_first_int(r"\bresets(?:_delta)?\s*=\s*(\d+)", line),
            "bo_drain": _re_first_int(r"\bbo_drain\s*=\s*(\d+)", line),
            "gpuvm_enabled": True if ("gpuvm=1" in low or "gpuvm=true" in low or "gpuvm_enabled=true" in low) else None,
            "bit_exact": _to_bool(re.search(r"bit[_ ]?exact\s*=\s*([A-Za-z0-9]+)", line).group(1))
            if re.search(r"bit[_ ]?exact\s*=\s*([A-Za-z0-9]+)", line)
            else None,
            "status": _line_status_token(line) if _line_status_token(line) in ("PASS", "FAIL") else "PASS",
        }
        for k, src in (("errors_delta", "errors_delta"), ("resets_delta", "resets_delta"), ("bo_drain", "bo_drain")):
            if item.get(k) is None and meta.get(src) is not None:
                item[k] = meta[src]
        if item.get("gpuvm_enabled") is None and meta.get("gpuvm_enabled") is not None:
            item["gpuvm_enabled"] = meta["gpuvm_enabled"]
        if source_label:
            item["notes"] = f"source={source_label}"
        entries.append(_vcn_entry_from_dict(item))
    return entries, meta


def parse_vcn_report_file(
    path: str | pathlib.Path, *, source_label: str = ""
) -> tuple[list[MediaBenchEntry], dict[str, Any]]:
    p = pathlib.Path(path)
    text = p.read_text(encoding="utf-8")
    stripped = text.lstrip()
    if stripped.startswith(("{", "[")):
        try:
            obj = json.loads(text)
        except json.JSONDecodeError:
            obj = None
        if isinstance(obj, Mapping):
            meta: dict[str, Any] = {}
            ctr = obj.get("counters") if isinstance(obj.get("counters"), Mapping) else {}
            for key in ("decodes_delta", "errors_delta", "resets_delta", "bo_drain", "gpuvm_enabled"):
                if key in obj:
                    meta[key] = obj[key]
                elif key in ctr:
                    meta[key] = ctr[key]
            items = obj.get("codecs") or obj.get("media") or obj.get("decodes") or obj.get("workloads") or []
            entries: list[MediaBenchEntry] = []
            if isinstance(items, Mapping):
                items = [dict(v, workload=k) if isinstance(v, Mapping) else {"workload": k} for k, v in items.items()]
            for item in items:
                if isinstance(item, Mapping):
                    merged = {"workload": item.get("workload") or item.get("name") or _vcn_workload_slug(str(item.get("codec") or ""), str(item.get("resolution") or ""))}
                    merged.update(item)
                    for k in ("errors_delta", "resets_delta", "bo_drain", "gpuvm_enabled"):
                        if merged.get(k) is None and meta.get(k) is not None:
                            merged[k] = meta[k]
                    entries.append(_vcn_entry_from_dict(merged))
            label = source_label or p.name
            if label:
                entries = [dataclasses.replace(e, notes=(e.notes + " " if e.notes else "") + f"source={label}") for e in entries]
            return entries, meta
    return parse_vcn_report_text(text, source_label=source_label or p.name)


def _sensors_from_dict(raw: Mapping[str, Any]) -> GpuSensorTelemetry:
    def f(*keys: str, scale: float = 1.0) -> float | None:
        for k in keys:
            if k in raw and raw[k] is not None:
                v = _to_float(raw.get(k))
                if v is not None:
                    return round(v / scale, 3) if scale != 1.0 else v
        return None

    gpu_temp_mc = _to_float(raw.get("debug.phx_smc_gpu_temp_mc"))
    gpu_mw = _to_float(raw.get("debug.phx_smc_gpu_mw"))
    gfx_temp_raw = _to_float(raw.get("debug.phx_pm_gfx_temp", raw.get("telemetry.gfx_temp_mc")))
    apu_mw = _to_float(raw.get("debug.phx_pm_apu_mw", raw.get("telemetry.apu_mw")))
    return GpuSensorTelemetry(
        smc_tg0d_c=f("smc_tg0d_c", "TG0D", "tg0d_c") if f("smc_tg0d_c", "TG0D", "tg0d_c") is not None else (
            round(gpu_temp_mc / 1000.0, 2) if gpu_temp_mc is not None and gpu_temp_mc > -1000 else None
        ),
        smc_pcpg_w=f("smc_pcpg_w", "PCPG", "pcpg_w") if f("smc_pcpg_w", "PCPG", "pcpg_w") is not None else (
            round(gpu_mw / 1000.0, 2) if gpu_mw is not None else None
        ),
        ioaccel_gpu_core_clock_mhz=f(
            "ioaccel_gpu_core_clock_mhz", "GPU Core Clock", "gpu_core_clock_mhz"
        ),
        ioaccel_gpu_memory_clock_mhz=f(
            "ioaccel_gpu_memory_clock_mhz", "GPU Memory Clock", "gpu_memory_clock_mhz"
        ),
        ioaccel_temp_c=f("ioaccel_temp_c", "Temperature(C)", "ioaccel_temperature_c"),
        ioaccel_total_power_w=f("ioaccel_total_power_w", "Total Power(W)", "ioaccel_power_w"),
        gfxclk_mhz=f("gfxclk_mhz", "debug.phx_pm_gfxclk", "telemetry.gfxclk_mhz"),
        gpu_busy_pct=f("gpu_busy_pct", "debug.phx_pm_busy", "telemetry.busy_pct", "Device Utilization %"),
        apu_watts=f("apu_watts") if f("apu_watts") is not None else (
            round(apu_mw / 1000.0, 2) if apu_mw is not None else None
        ),
        gfx_temp_c=f("gfx_temp_c") if f("gfx_temp_c") is not None else (
            round(gfx_temp_raw / 100.0, 2) if gfx_temp_raw is not None and gfx_temp_raw > 200 else gfx_temp_raw
        ),
        soc_temp_c=f("soc_temp_c"),
        cpu_temp_c=f("cpu_temp_c"),
        vram_used_bytes=_to_int(raw.get("vram_used_bytes") if "vram_used_bytes" in raw else raw.get("debug.phx_vram_used_bytes", raw.get("telemetry.vram_used_bytes"))),
        nmtrust_passed=_to_int(raw.get("nmtrust_passed") if "nmtrust_passed" in raw else raw.get("telemetry.nmtrust_passed")),
        notes=str(raw.get("notes") or ""),
    )


def parse_sensors_text(text: str, *, source_label: str = "") -> GpuSensorTelemetry:
    data: dict[str, Any] = {}
    key_patterns = {
        "smc_tg0d_c": r"\b(?:smc_tg0d_c|TG0D)\b[^0-9\-+]*(-?[0-9]+(?:\.[0-9]+)?)",
        "smc_pcpg_w": r"\b(?:smc_pcpg_w|PCPG)\b[^0-9\-+]*(-?[0-9]+(?:\.[0-9]+)?)",
        "ioaccel_gpu_core_clock_mhz": r'"GPU Core Clock"\s*=\s*([0-9]+(?:\.[0-9]+)?)',
        "ioaccel_gpu_memory_clock_mhz": r'"GPU Memory Clock"\s*=\s*([0-9]+(?:\.[0-9]+)?)',
        "ioaccel_temp_c": r'"Temperature\(C\)"\s*=\s*(-?[0-9]+(?:\.[0-9]+)?)',
        "ioaccel_total_power_w": r'"Total Power\(W\)"\s*=\s*([0-9]+(?:\.[0-9]+)?)',
        "gfxclk_mhz": r"\b(?:debug\.phx_pm_gfxclk|gfxclk_mhz)\s*[= ]\s*([0-9]+(?:\.[0-9]+)?)",
        "gpu_busy_pct": r"\b(?:debug\.phx_pm_busy|gpu_busy_pct)\s*[= ]\s*([0-9]+(?:\.[0-9]+)?)",
        "apu_watts": r"\bapu_watts\s*=\s*([0-9]+(?:\.[0-9]+)?)",
        "vram_used_bytes": r"\b(?:vram_used_bytes|debug\.phx_vram_used_bytes)\s*[= ]\s*([0-9]+)",
    }
    for key, pat in key_patterns.items():
        val = _re_first_float(pat, text)
        if val is not None:
            data[key] = val
    gpu_temp_mc = _re_first_float(r"\bdebug\.phx_smc_gpu_temp_mc\s*=\s*(-?[0-9]+)", text)
    if gpu_temp_mc is not None and "smc_tg0d_c" not in data:
        data["debug.phx_smc_gpu_temp_mc"] = gpu_temp_mc
    gpu_mw = _re_first_float(r"\bdebug\.phx_smc_gpu_mw\s*=\s*(-?[0-9]+)", text)
    if gpu_mw is not None and "smc_pcpg_w" not in data:
        data["debug.phx_smc_gpu_mw"] = gpu_mw
    apu_mw = _re_first_float(r"\b(?:debug\.phx_pm_apu_mw|telemetry\.apu_mw)\s*[= ]\s*([0-9]+)", text)
    if apu_mw is not None and "apu_watts" not in data:
        data["debug.phx_pm_apu_mw"] = apu_mw
    gfx_temp = _re_first_float(r"\b(?:debug\.phx_pm_gfx_temp|telemetry\.gfx_temp_mc)\s*[= ]\s*([0-9]+)", text)
    if gfx_temp is not None:
        data["debug.phx_pm_gfx_temp"] = gfx_temp
    if source_label:
        data["notes"] = f"source={source_label}"
    return _sensors_from_dict(data)


def parse_sensors_report_file(path: str | pathlib.Path) -> GpuSensorTelemetry:
    p = pathlib.Path(path)
    text = p.read_text(encoding="utf-8")
    stripped = text.lstrip()
    if stripped.startswith("{"):
        try:
            obj = json.loads(text)
        except json.JSONDecodeError:
            obj = None
        if isinstance(obj, Mapping):
            if isinstance(obj.get("sensors"), Mapping):
                return _sensors_from_dict(obj["sensors"])
            return _sensors_from_dict(obj)
    return parse_sensors_text(text, source_label=p.name)


# --------------------------------------------------------------------------- #
# Wave 6 Final Parsers: G1 Metal Probe, G2 3D Probes, Tessellation Safety Gate
# --------------------------------------------------------------------------- #

def _g1_metal_result_from_dict(item: Mapping[str, Any]) -> RenderG1MetalSceneResult:
    scene = str(item.get("scene") or item.get("name") or "").strip()
    mode = str(item.get("mode") or item.get("render_mode") or "optin").strip().lower()
    raw_status = item.get("status")
    if isinstance(raw_status, bool):
        status = "PASS" if raw_status else "FAIL"
    else:
        status = str(raw_status or "PASS").upper()
    return RenderG1MetalSceneResult(
        scene=scene,
        mode=mode,
        status=status,
        pixels=_to_int(item.get("pixels") if "pixels" in item else item.get("total_pixels")),
        exact_pixels=_to_int(item.get("exact_pixels") if "exact_pixels" in item else item.get("exact")),
        elapsed_ms=_to_float(item.get("elapsed_ms") if "elapsed_ms" in item else item.get("gpu_ms")),
        gpu_calls=_to_int(item.get("gpu_calls")),
        dry_run=bool(_to_bool(item.get("dry_run")) or mode == "dry-run"),
        notes=str(item.get("notes") or ""),
    )


def parse_g1_metal_report_text(text: str, *, source_label: str = "") -> list[RenderG1MetalSceneResult]:
    """Parse tools/metal_native_render_g1_probe.m --dry-run or --live stdout."""
    results: list[RenderG1MetalSceneResult] = []
    mode = "optin"
    is_dry = False
    m_mode = re.search(r"metal_native_render_g1_probe:\s*MODE=(\S+)", text)
    if m_mode and m_mode.group(1).lower() == "dry-run":
        is_dry = True
        mode = "dry-run"
    m_rm = re.search(r"\brender_mode=(optin|control)\b", text)
    if m_rm and not is_dry:
        mode = m_rm.group(1).lower()

    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        m_live = re.match(r"^scene\s+([A-Za-z0-9_-]+)\s*:\s*(PASS|FAIL)\b(.*)", line)
        if m_live:
            scene = m_live.group(1)
            status = m_live.group(2).upper()
            rest = m_live.group(3)
            pixels = _re_first_int(r"\bpixels=(\d+)", rest)
            exact = None
            m_ex = re.search(r"\bexact=(\d+)/(\d+)", rest)
            if m_ex:
                exact = int(m_ex.group(1))
                if pixels is None:
                    pixels = int(m_ex.group(2))
            elapsed = _re_first_float(r"\belapsed_ms=([0-9]+(?:\.[0-9]+)?)", rest)
            gpu_calls = _re_first_int(r"\bgpu_calls=(\d+)", rest)
            err_m = re.search(r"\berror=([^\s]+)", rest)
            notes_parts: list[str] = []
            if err_m:
                notes_parts.append(f"error={err_m.group(1)}")
            if source_label:
                notes_parts.append(f"source={source_label}")
            results.append(
                RenderG1MetalSceneResult(
                    scene=scene,
                    mode=mode,
                    status=status,
                    pixels=pixels,
                    exact_pixels=exact,
                    elapsed_ms=elapsed,
                    gpu_calls=gpu_calls,
                    dry_run=False,
                    notes="; ".join(notes_parts),
                )
            )
            continue
        m_plan = re.match(r"^plan:\s*scene=([A-Za-z0-9_-]+)\b(.*)", line)
        if m_plan and is_dry:
            scene = m_plan.group(1)
            rest = m_plan.group(2)
            pixels = _re_first_int(r"\bpixels=(\d+)", rest)
            results.append(
                RenderG1MetalSceneResult(
                    scene=scene,
                    mode="dry-run",
                    status="PASS",
                    pixels=pixels,
                    exact_pixels=pixels,
                    elapsed_ms=None,
                    gpu_calls=0,
                    dry_run=True,
                    notes=f"source={source_label}" if source_label else "dry-run plan",
                )
            )
    return results


def parse_g1_metal_report_file(path: str | pathlib.Path) -> list[RenderG1MetalSceneResult]:
    p = pathlib.Path(path)
    text = p.read_text(encoding="utf-8")
    stripped = text.lstrip()
    if stripped.startswith(("{", "[")):
        try:
            obj = json.loads(text)
        except json.JSONDecodeError:
            obj = None
        if isinstance(obj, list):
            return [_g1_metal_result_from_dict(x) for x in obj if isinstance(x, Mapping)]
        if isinstance(obj, Mapping):
            items = obj.get("scenes") or obj.get("g1_metal_scenes") or obj.get("results") or []
            if isinstance(items, list):
                return [_g1_metal_result_from_dict(x) for x in items if isinstance(x, Mapping)]
    return parse_g1_metal_report_text(text, source_label=p.name)


def _g2_result_from_dict(item: Mapping[str, Any]) -> RenderG2SceneResult:
    scene = str(item.get("scene") or item.get("name") or "").strip()
    probe = str(item.get("probe") or ("standalone" if scene.startswith("3d-") else "metal")).strip().lower()
    mode = str(item.get("mode") or item.get("render_mode") or "optin").strip().lower()
    raw_status = item.get("status")
    if isinstance(raw_status, bool):
        status = "PASS" if raw_status else "FAIL"
    else:
        status = str(raw_status or "PASS").upper()
    return RenderG2SceneResult(
        scene=scene,
        probe=probe,
        mode=mode,
        status=status,
        gpu_ms=_to_float(item.get("gpu_ms") if "gpu_ms" in item else item.get("elapsed_ms")),
        total_pixels=_to_int(item.get("total_pixels") if "total_pixels" in item else item.get("pixels")),
        exact_pixels=_to_int(item.get("exact_pixels") if "exact_pixels" in item else item.get("exact")),
        within_tol_pixels=_to_int(item.get("within_tol_pixels") if "within_tol_pixels" in item else item.get("within_tol")),
        max_delta=_to_int(item.get("max_delta")),
        rt_count=_to_int(item.get("rt_count")),
        fence_ok=_to_bool(item.get("fence_ok") if "fence_ok" in item else item.get("fence")),
        depth_write_ok=_to_bool(item.get("depth_write_ok") if "depth_write_ok" in item else item.get("depth_write")),
        fail_closed_ok=_to_bool(item.get("fail_closed_ok") if "fail_closed_ok" in item else item.get("fail_closed")),
        gpu_calls=_to_int(item.get("gpu_calls")),
        dry_run=bool(_to_bool(item.get("dry_run")) or mode == "dry-run"),
        notes=str(item.get("notes") or ""),
    )


def parse_g2_report_text(text: str, *, source_label: str = "") -> list[RenderG2SceneResult]:
    """Parse both tools/native_render_g2_probe.c and tools/metal_native_render_g2_probe.m stdout."""
    results: list[RenderG2SceneResult] = []
    metal_mode = "optin"
    metal_dry = False
    m_mm = re.search(r"metal_native_render_g2_probe:\s*MODE=(\S+)", text)
    if m_mm and m_mm.group(1).lower() == "dry-run":
        metal_dry = True
        metal_mode = "dry-run"
    m_rm = re.search(r"\brender_mode=(optin|control)\b", text)
    if m_rm and not metal_dry:
        metal_mode = m_rm.group(1).lower()

    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line:
            continue

        # 1. tools/native_render_g2_probe.c standalone format:
        #    DRY-RUN [3d-indexed-triangle-color] PASS ...
        #    LIVE    [3d-indexed-triangle-color] PASS 256x256 MRT1 draws=1 seq=... gpu=0.210ms fence=OK rt0_pixels=65536 exact=65536 within_tol=65536(tol=2) max_delta=0
        m_std = re.match(r"^(DRY-RUN|LIVE)\s+\[([^\]]+)\]\s+(PASS|FAIL)\b(.*)", line)
        if m_std:
            kind = m_std.group(1).upper()
            scene = m_std.group(2).strip()
            status = m_std.group(3).upper()
            rest = m_std.group(4)
            is_dry = kind == "DRY-RUN"
            gpu_ms = _re_first_float(r"\bgpu=([0-9]+(?:\.[0-9]+)?)\s*ms", rest)
            pixels = _re_first_int(r"\brt0_pixels=(\d+)", rest)
            if pixels is None:
                pixels = _re_first_int(r"\bpixels=(\d+)", rest)
            exact = _re_first_int(r"\bexact=(\d+)", rest)
            within_tol = _re_first_int(r"\bwithin_tol=(\d+)", rest)
            max_delta = _re_first_int(r"\bmax_delta=(\d+)", rest)
            rt_count = 2 if "MRT2" in rest else (1 if "MRT1" in rest else None)
            fence_ok: bool | None = None
            m_f = re.search(r"\bfence=(OK|MISMATCH)\b", rest)
            if m_f:
                fence_ok = m_f.group(1) == "OK"
            depth_ok: bool | None = None
            m_d = re.search(r"\bdepth_write=(OK|MISSING)\b", rest)
            if m_d:
                depth_ok = m_d.group(1) == "OK"
            fail_closed_ok = True if ("fail-closed" in rest.lower() and status == "PASS") else (
                False if ("fail-closed" in rest.lower() and status == "FAIL") else None
            )
            results.append(
                RenderG2SceneResult(
                    scene=scene,
                    probe="standalone",
                    mode="dry-run" if is_dry else "live",
                    status=status,
                    gpu_ms=gpu_ms,
                    total_pixels=pixels,
                    exact_pixels=exact,
                    within_tol_pixels=within_tol,
                    max_delta=max_delta,
                    rt_count=rt_count,
                    fence_ok=fence_ok,
                    depth_write_ok=depth_ok,
                    fail_closed_ok=fail_closed_ok,
                    gpu_calls=0 if is_dry else 1,
                    dry_run=is_dry,
                    notes=f"source={source_label}" if source_label else "",
                )
            )
            continue

        # 2. tools/metal_native_render_g2_probe.m live format:
        #    scene vbo_triangle: PASS pixels=4096 exact=4096/4096 elapsed_ms=0.210 gpu_calls=1
        m_met = re.match(r"^scene\s+([A-Za-z0-9_-]+)\s*:\s*(PASS|FAIL)\b(.*)", line)
        if m_met:
            scene = m_met.group(1)
            status = m_met.group(2).upper()
            rest = m_met.group(3)
            pixels = _re_first_int(r"\bpixels=(\d+)", rest)
            exact = None
            m_ex = re.search(r"\bexact=(\d+)/(\d+)", rest)
            if m_ex:
                exact = int(m_ex.group(1))
                if pixels is None:
                    pixels = int(m_ex.group(2))
            elapsed = _re_first_float(r"\belapsed_ms=([0-9]+(?:\.[0-9]+)?)", rest)
            gpu_calls = _re_first_int(r"\bgpu_calls=(\d+)", rest)
            rt_count = 2 if "mrt" in scene.lower() else 1
            fail_closed_ok = True if ("failclosed" in scene.lower() and status == "PASS") else (
                False if ("failclosed" in scene.lower() and status == "FAIL") else None
            )
            results.append(
                RenderG2SceneResult(
                    scene=scene,
                    probe="metal",
                    mode=metal_mode,
                    status=status,
                    gpu_ms=elapsed,
                    total_pixels=pixels,
                    exact_pixels=exact,
                    within_tol_pixels=exact,
                    max_delta=0 if (pixels is not None and exact == pixels) else None,
                    rt_count=rt_count,
                    fence_ok=None,
                    depth_write_ok=(True if "depth" in scene.lower() and status == "PASS" else None),
                    fail_closed_ok=fail_closed_ok,
                    gpu_calls=gpu_calls,
                    dry_run=False,
                    notes=f"source={source_label}" if source_label else "",
                )
            )
            continue

        # 3. tools/metal_native_render_g2_probe.m --dry-run plan lines
        m_plan = re.match(r"^plan:\s*scene=([A-Za-z0-9_-]+)\b(.*)", line)
        if m_plan and metal_dry:
            scene = m_plan.group(1)
            rest = m_plan.group(2)
            pixels = _re_first_int(r"\bpixels=(\d+)", rest)
            results.append(
                RenderG2SceneResult(
                    scene=scene,
                    probe="metal",
                    mode="dry-run",
                    status="PASS",
                    gpu_ms=None,
                    total_pixels=pixels,
                    exact_pixels=pixels,
                    within_tol_pixels=pixels,
                    max_delta=0,
                    rt_count=2 if "mrt" in scene.lower() else 1,
                    fail_closed_ok=(True if "failclosed" in scene.lower() else None),
                    gpu_calls=0,
                    dry_run=True,
                    notes=f"source={source_label}" if source_label else "dry-run plan",
                )
            )
    return results


def parse_g2_report_file(path: str | pathlib.Path) -> list[RenderG2SceneResult]:
    p = pathlib.Path(path)
    text = p.read_text(encoding="utf-8")
    stripped = text.lstrip()
    if stripped.startswith(("{", "[")):
        try:
            obj = json.loads(text)
        except json.JSONDecodeError:
            obj = None
        if isinstance(obj, list):
            return [_g2_result_from_dict(x) for x in obj if isinstance(x, Mapping)]
        if isinstance(obj, Mapping):
            items = obj.get("scenes") or obj.get("g2_scenes") or obj.get("results") or []
            if isinstance(items, list):
                return [_g2_result_from_dict(x) for x in items if isinstance(x, Mapping)]
    return parse_g2_report_text(text, source_label=p.name)


def _tess_gate_from_dict(raw: Mapping[str, Any]) -> TessellationSafetyGateReport:
    defects_raw = raw.get("defects_verified") or ()
    defects = tuple(str(x) for x in defects_raw) if isinstance(defects_raw, (list, tuple)) else ()
    return TessellationSafetyGateReport(
        offline_synth_checks_passed=_to_int(raw.get("offline_synth_checks_passed")),
        offline_synth_checks_total=_to_int(raw.get("offline_synth_checks_total")),
        offline_wiring_tests_passed=_to_int(raw.get("offline_wiring_tests_passed")),
        offline_wiring_tests_total=_to_int(raw.get("offline_wiring_tests_total")),
        spirv_val_passed=_to_bool(raw.get("spirv_val_passed")),
        defects_verified=defects,
        staged_bundle_verified=_to_bool(raw.get("staged_bundle_verified")),
        trust_list_verified=_to_bool(raw.get("trust_list_verified")),
        rollback_verified=_to_bool(raw.get("rollback_verified")),
        live_executed=bool(_to_bool(raw.get("live_executed"))),
        hang_kills_delta=_to_int(raw.get("hang_kills_delta")),
        fault_deltas_clean=_to_bool(raw.get("fault_deltas_clean")),
        status=str(raw.get("status") or "PASS").upper(),
        notes=str(raw.get("notes") or ""),
    )


def parse_tess_gate_report_text(text: str, *, source_label: str = "") -> TessellationSafetyGateReport:
    """Parse post-PR #128 tessellation synth/wiring & controlled live readiness report."""
    synth_pass = synth_total = None
    m_synth = re.search(
        r"test_nmplugin_tess_synth:\s*(PASS|FAIL)\s*\((\d+)\s+checks?,\s*(\d+)\s+failures?\)",
        text,
        flags=re.IGNORECASE,
    )
    if m_synth:
        synth_total = int(m_synth.group(2))
        synth_fail = int(m_synth.group(3))
        synth_pass = max(0, synth_total - synth_fail)
    else:
        m_sc = re.search(r"offline_synth_checks\s*=\s*(\d+)\s*/\s*(\d+)", text)
        if m_sc:
            synth_pass, synth_total = int(m_sc.group(1)), int(m_sc.group(2))

    wiring_pass = wiring_total = None
    m_wire = re.search(r"Ran\s+(\d+)\s+tests?\s+in\b.*?\n\s*(OK|FAILED)", text, flags=re.DOTALL)
    if m_wire:
        wiring_total = int(m_wire.group(1))
        wiring_pass = wiring_total if m_wire.group(2) == "OK" else 0
    else:
        m_wc = re.search(r"offline_wiring_tests\s*=\s*(\d+)\s*/\s*(\d+)", text)
        if m_wc:
            wiring_pass, wiring_total = int(m_wc.group(1)), int(m_wc.group(2))

    spirv_val: bool | None = None
    if re.search(r"spirv-val\s*[:=]?\s*(PASS|OK|true|1)\b", text, re.I):
        spirv_val = True
    elif re.search(r"spirv-val\s*[:=]?\s*(FAIL|false|0)\b", text, re.I):
        spirv_val = False

    defects: list[str] = []
    for tok in (
        "tcs_nan_neg_outer_gate",
        "patch_id_factor_indexing",
        "patch_draw_range_bounds",
        "instance_count_zero",
        "nan_safe_max_tess_factor",
    ):
        if tok in text:
            defects.append(tok)

    staged_ok = _to_bool(re.search(r"staged_bundle_verified\s*=\s*(\w+)", text).group(1)) if re.search(
        r"staged_bundle_verified\s*=\s*(\w+)", text
    ) else None
    trust_ok = _to_bool(re.search(r"trust_list_verified\s*=\s*(\w+)", text).group(1)) if re.search(
        r"trust_list_verified\s*=\s*(\w+)", text
    ) else None
    rollback_ok = _to_bool(re.search(r"rollback_verified\s*=\s*(\w+)", text).group(1)) if re.search(
        r"rollback_verified\s*=\s*(\w+)", text
    ) else None
    live_exec = bool(
        _to_bool(re.search(r"live_executed\s*=\s*(\w+)", text).group(1))
        if re.search(r"live_executed\s*=\s*(\w+)", text)
        else False
    )
    hang_delta = _re_first_int(r"(?:debug\.phx_)?hang_kills(?:_delta)?\s*=\s*(-?\d+)", text)
    faults_clean = _to_bool(re.search(r"fault_deltas_clean\s*=\s*(\w+)", text).group(1)) if re.search(
        r"fault_deltas_clean\s*=\s*(\w+)", text
    ) else None

    status = "PASS"
    if (
        re.search(r"RESULT:\s*FAIL|test_nmplugin_tess_synth:\s*FAIL|\bFAILED\b", text)
        or (hang_delta is not None and hang_delta != 0)
        or faults_clean is False
        or spirv_val is False
    ):
        status = "FAIL"
    return TessellationSafetyGateReport(
        offline_synth_checks_passed=synth_pass,
        offline_synth_checks_total=synth_total,
        offline_wiring_tests_passed=wiring_pass,
        offline_wiring_tests_total=wiring_total,
        spirv_val_passed=spirv_val,
        defects_verified=tuple(defects),
        staged_bundle_verified=staged_ok,
        trust_list_verified=trust_ok,
        rollback_verified=rollback_ok,
        live_executed=live_exec,
        hang_kills_delta=hang_delta,
        fault_deltas_clean=faults_clean,
        status=status,
        notes=f"source={source_label}" if source_label else "",
    )


def parse_tess_gate_report_file(path: str | pathlib.Path) -> TessellationSafetyGateReport:
    p = pathlib.Path(path)
    text = p.read_text(encoding="utf-8")
    stripped = text.lstrip()
    if stripped.startswith("{"):
        try:
            obj = json.loads(text)
        except json.JSONDecodeError:
            obj = None
        if isinstance(obj, Mapping):
            inner = obj.get("tess_gate") if isinstance(obj.get("tess_gate"), Mapping) else obj
            return _tess_gate_from_dict(inner)
    return parse_tess_gate_report_text(text, source_label=p.name)


def _find_nonfinite(obj: Any, path: str = "$") -> list[str]:
    errs: list[str] = []
    if isinstance(obj, float) and (math.isnan(obj) or math.isinf(obj)):
        errs.append(f"{path}: non-finite number")
    elif isinstance(obj, Mapping):
        for k, v in obj.items():
            errs.extend(_find_nonfinite(v, f"{path}.{k}"))
    elif isinstance(obj, list):
        for i, v in enumerate(obj):
            errs.extend(_find_nonfinite(v, f"{path}[{i}]"))
    return errs


def validate_benchmark_payload(raw: Any) -> list[str]:
    """Strict, offline schema validation for benchmark input payloads."""
    errors: list[str] = []
    if not isinstance(raw, Mapping):
        return ["top-level JSON value must be an object"]
    errors.extend(_find_nonfinite(raw))
    if errors:
        return errors

    schema = str(raw.get("schema") or "")
    tool = str(raw.get("tool") or "")

    if schema.startswith("nullarc-compat-matrix/"):
        if not schema.startswith(COMPAT_MATRIX_SCHEMA.split("/")[0] + "/"):
            errors.append(f"unexpected compat-matrix schema {schema!r}")
        cases = raw.get("cases")
        if cases is not None and not isinstance(cases, list):
            errors.append("compat-matrix 'cases' must be a list")
        elif isinstance(cases, list):
            for i, c in enumerate(cases):
                if not isinstance(c, Mapping):
                    errors.append(f"cases[{i}] must be an object")
                    continue
                if not isinstance(c.get("case_id"), str) or not c.get("case_id"):
                    errors.append(f"cases[{i}].case_id must be a non-empty string")
        return errors

    if tool == "nullarc_bench":
        results = raw.get("results")
        if not isinstance(results, Mapping):
            errors.append("nullarc_bench 'results' must be an object")
        else:
            for k, v in results.items():
                if not isinstance(k, str):
                    errors.append("results keys must be strings")
                if isinstance(v, (Mapping, list)):
                    errors.append(f"results[{k!r}] must be a scalar")
        return errors

    if schema.startswith("nullarc-bench-snapshot/"):
        suffix = schema.rsplit("/", 1)[-1]
        if suffix not in ("1", "2"):
            errors.append(f"unsupported snapshot schema version {schema!r}")
        backends = raw.get("backends")
        if backends is not None:
            if not isinstance(backends, list):
                errors.append("'backends' must be a list")
            else:
                for i, b in enumerate(backends):
                    if not isinstance(b, Mapping):
                        errors.append(f"backends[{i}] must be an object")
                        continue
                    if not isinstance(b.get("backend"), str) or not b.get("backend"):
                        errors.append(f"backends[{i}].backend must be a non-empty string")
                    if not isinstance(b.get("workload", ""), str):
                        errors.append(f"backends[{i}].workload must be a string")
                    for num_key in ("latency_ms", "us_per_cb", "throughput"):
                        v = b.get(num_key)
                        if v is not None and (isinstance(v, bool) or not isinstance(v, (int, float))):
                            errors.append(f"backends[{i}].{num_key} must be numeric or null")
        media = raw.get("media")
        if media is not None:
            if not isinstance(media, list):
                errors.append("'media' must be a list")
            else:
                for i, m in enumerate(media):
                    if not isinstance(m, Mapping):
                        errors.append(f"media[{i}] must be an object")
                        continue
                    if not isinstance(m.get("workload", ""), str) or not isinstance(m.get("codec", ""), str):
                        errors.append(f"media[{i}] workload/codec must be strings")
        desktop = raw.get("desktop")
        if desktop is not None and not isinstance(desktop, Mapping):
            errors.append("'desktop' must be an object")
        fault_deltas = None
        if isinstance(desktop, Mapping):
            fault_deltas = desktop.get("fault_deltas")
        if fault_deltas is None:
            fault_deltas = raw.get("fault_deltas")
        if fault_deltas is not None:
            if not isinstance(fault_deltas, Mapping):
                errors.append("'fault_deltas' must be an object")
            else:
                for k, v in fault_deltas.items():
                    if v is None:
                        continue
                    if isinstance(v, bool) or not isinstance(v, int):
                        errors.append(f"fault_deltas[{k!r}] must be an integer or null")
        g1 = raw.get("render_g1") if "render_g1" in raw else raw.get("g1")
        if g1 is not None:
            if not isinstance(g1, (list, Mapping)):
                errors.append("'render_g1' must be a list or object")
            elif isinstance(g1, list):
                for i, item in enumerate(g1):
                    if not isinstance(item, Mapping):
                        errors.append(f"render_g1[{i}] must be an object")
                    elif not isinstance(item.get("scene", ""), str):
                        errors.append(f"render_g1[{i}].scene must be a string")
        blit = raw.get("blit_suite") if "blit_suite" in raw else raw.get("blit")
        if blit is not None and not isinstance(blit, (list, Mapping)):
            errors.append("'blit_suite' must be an object")
        air = raw.get("air_nir") if "air_nir" in raw else raw.get("air_nir_tex")
        if air is not None and not isinstance(air, Mapping):
            errors.append("'air_nir' must be an object")
        sensors = raw.get("sensors") if "sensors" in raw else raw.get("gpu_sensors")
        if sensors is not None and not isinstance(sensors, Mapping):
            errors.append("'sensors' must be an object")
        g1m = raw.get("g1_metal_scenes") if "g1_metal_scenes" in raw else raw.get("render_g1_metal")
        if g1m is not None and not isinstance(g1m, (list, Mapping)):
            errors.append("'g1_metal_scenes' must be a list or object")
        g2 = raw.get("g2_scenes") if "g2_scenes" in raw else raw.get("render_g2")
        if g2 is not None and not isinstance(g2, (list, Mapping)):
            errors.append("'g2_scenes' must be a list or object")
        tg = raw.get("tess_gate") if "tess_gate" in raw else raw.get("tessellation_gate")
        if tg is not None and not isinstance(tg, Mapping):
            errors.append("'tess_gate' must be an object")
        return errors

    # Unknown / legacy bare payload: accept only if it has standard snapshot structure.
    known = {"release", "backends", "media", "desktop", "fault_deltas", "hardware"}
    if not any(k in raw for k in known):
        errors.append("unrecognized benchmark payload: missing schema/tool and no standard snapshot fields")
    return errors


def validate_dashboard_report_dict(report: Mapping[str, Any]) -> list[str]:
    """Validate the versioned dashboard output JSON bundle."""
    errors: list[str] = []
    if not isinstance(report, Mapping):
        return ["report must be an object"]
    schema = str(report.get("schema") or "")
    if schema != DASHBOARD_REPORT_SCHEMA:
        errors.append(f"report schema {schema!r} != {DASHBOARD_REPORT_SCHEMA!r}")
    for key in (
        "generated_utc",
        "releases",
        "snapshots",
        "backend_rows",
        "media_rows",
        "desktop_rows",
        "g1_rows",
        "blit_rows",
        "air_nir_rows",
        "sensor_rows",
        "release_notes_rows",
        "regressions",
        "has_any_fault_drift",
        "passed",
    ):
        if key not in report:
            errors.append(f"missing report key {key!r}")
    if not isinstance(report.get("releases"), list):
        errors.append("report.releases must be a list")
    if not isinstance(report.get("passed"), bool):
        errors.append("report.passed must be a boolean")
    errors.extend(_find_nonfinite(report))
    return errors


# --------------------------------------------------------------------------- #
# Ingestion Adapters (compat_matrix, nullarc_bench, standardized snapshot)
# --------------------------------------------------------------------------- #

def _merge_fault_deltas(existing: dict[str, int | None], incoming: Mapping[str, Any]) -> dict[str, int | None]:
    out = dict(existing)
    for k in FAULT_SYSCTLS:
        if k in incoming:
            val = _to_int(incoming[k])
            if val is None:
                continue
            prev = out.get(k)
            if prev is None:
                out[k] = val
            else:
                out[k] = prev + val
    for k, raw_v in incoming.items():
        if k not in FAULT_SYSCTLS:
            val = _to_int(raw_v)
            if val is not None:
                prev = out.get(k)
                out[k] = val if prev is None else (prev + val)
    return out


def _ingest_compat_matrix(raw: Mapping[str, Any], *, source_label: str, release_override: str | None = None) -> BenchmarkSnapshot:
    os_info = raw.get("os") if isinstance(raw.get("os"), Mapping) else {}
    macos_ver = str(os_info.get("macos_version") or "")
    macos_build = str(os_info.get("macos_build") or "")
    if macos_ver and macos_build:
        macos_ver = f"{macos_ver} ({macos_build})"

    ts = str(raw.get("timestamp_utc") or "")
    release = release_override or str(raw.get("release") or raw.get("label") or source_label)

    # Extract kext build from preflight / baseline / first case.
    kext_build: int | None = None
    for key in ("telemetry_snapshot", "telemetry_baseline", "preflight_snapshot"):
        snap = raw.get(key)
        if isinstance(snap, Mapping) and snap.get("phx_build") is not None:
            kext_build = _to_int(snap.get("phx_build"))
            break

    cases = raw.get("cases") if isinstance(raw.get("cases"), list) else []
    backends: list[BackendBenchEntry] = []
    media: list[MediaBenchEntry] = []
    g1_scenes: list[RenderG1SceneResult] = []
    fault_deltas: dict[str, int | None] = {k: 0 for k in FAULT_SYSCTLS}
    saw_watchdog = False
    ws_stable: bool | None = None
    zc_flips_total = 0
    saw_zc_flips = False
    zc_enabled_flag: int | None = None

    for c in cases:
        if not isinstance(c, Mapping):
            continue
        case_id = str(c.get("case_id") or "")
        suite = str(c.get("suite") or "")
        status = str(c.get("status") or ("PLANNED" if raw.get("mode") == "dry-run" else "UNKNOWN"))
        metrics = c.get("metrics") if isinstance(c.get("metrics"), Mapping) else {}
        wd = c.get("watchdog") if isinstance(c.get("watchdog"), Mapping) else {}
        post = c.get("post") if isinstance(c.get("post"), Mapping) else {}
        pre = c.get("pre") if isinstance(c.get("pre"), Mapping) else {}

        if kext_build is None and post.get("phx_build") is not None:
            kext_build = _to_int(post.get("phx_build"))
        if kext_build is None and pre.get("phx_build") is not None:
            kext_build = _to_int(pre.get("phx_build"))

        if wd:
            saw_watchdog = True
            fd = wd.get("fault_deltas")
            if isinstance(fd, Mapping):
                fault_deltas = _merge_fault_deltas(fault_deltas, fd)
            if "windowserver_pid_changed" in wd:
                changed = _to_bool(wd.get("windowserver_pid_changed"))
                if changed is True:
                    ws_stable = False
                elif changed is False and ws_stable is None:
                    ws_stable = True
            zc_d = _to_int(wd.get("zc_flips_delta"))
            if zc_d is not None:
                zc_flips_total += max(zc_d, 0)
                saw_zc_flips = True

        if post.get("zc_enabled") is not None:
            zc_enabled_flag = _to_int(post.get("zc_enabled"))

        # Skip non-executed cases for performance rows unless metrics exist.
        if status in ("SKIPPED", "PLANNED") and not metrics:
            continue

        # Latency: prefer explicit latency_ms, fallback to wall_sec * 1000.
        # SKIPPED/PLANNED rows were not executed, so wall_sec is not a latency sample.
        lat_ms = None
        us_per_cb = None
        if status.upper() not in ("SKIPPED", "PLANNED"):
            lat_ms = _to_float(metrics.get("latency_ms"))
            if lat_ms is None and metrics.get("wall_sec") is not None:
                ws_val = _to_float(metrics.get("wall_sec"))
                if ws_val is not None:
                    lat_ms = round(ws_val * 1000.0, 4)
            us_per_cb = _to_float(metrics.get("us_per_cb"))

        if case_id in _COMPAT_CASE_BACKEND_MAP:
            workload, backend = _COMPAT_CASE_BACKEND_MAP[case_id]
            cat = "render" if suite == "render" else ("blit" if "blit" in case_id else "compute")
            tps = _to_float(metrics.get("tokens_per_sec"))
            backends.append(
                BackendBenchEntry(
                    workload=workload,
                    backend=backend,
                    category=cat,
                    latency_ms=lat_ms,
                    us_per_cb=us_per_cb,
                    throughput=tps,
                    throughput_unit="tok/s" if tps is not None else "",
                    bit_exact=_compat_status_bit_exact(status),
                    status=status,
                    notes=str(c.get("title") or ""),
                )
            )
            if backend == "native_render_g1":
                g1_scene = workload if workload in G1_SCENES else (
                    str(metrics.get("scene") or c.get("scene") or "ws-desktop-bg-window")
                )
                g1_scenes.append(
                    _g1_result_from_dict(
                        {
                            "scene": g1_scene,
                            "run": metrics.get("run", 1),
                            "status": status,
                            "gpu_ms": lat_ms,
                            "total_pixels": metrics.get("total_pixels", metrics.get("pixels")),
                            "exact_pixels": metrics.get("exact_pixels", metrics.get("exact")),
                            "within_tol_pixels": metrics.get("within_tol_pixels", metrics.get("within_tol")),
                            "tol_lsb": metrics.get("tol_lsb", metrics.get("tol")),
                            "max_delta": metrics.get("max_delta"),
                            "pad_bytes": metrics.get("pad_bytes", metrics.get("pad")),
                            "pad_corruptions": metrics.get("pad_corruptions", metrics.get("corrupt")),
                            "fence_ok": metrics.get("fence_ok", metrics.get("fence")),
                            "ib_dwords": metrics.get("ib_dwords", metrics.get("ib")),
                            "notes": str(c.get("title") or ""),
                        }
                    )
                )
        elif suite == "video" or case_id.startswith("video_"):
            res = "4K" if "4k" in case_id.lower() else ("1080p" if "1080p" in case_id.lower() else "unknown")
            codec = "HEVC Main10" if "hevc" in case_id.lower() else ("AV1" if "av1" in case_id.lower() else "H.264/HEVC")
            stapm = _to_float(post.get("stapm_cur_mw_raw"))
            wd_faults = wd.get("fault_deltas") if isinstance(wd.get("fault_deltas"), Mapping) else {}
            fps = _to_float(metrics.get("fps"))
            media.append(
                MediaBenchEntry(
                    workload=case_id,
                    codec=codec,
                    resolution=res,
                    decode_fps=fps,
                    cpu_pct_hw=_to_float(metrics.get("cpu_pct_hw")),
                    cpu_pct_sw=_to_float(metrics.get("cpu_pct_sw")),
                    cpu_reduction_pct=_to_float(metrics.get("cpu_reduction_pct")),
                    stapm_watts=stapm,
                    gfx_temp_c=_to_float(post.get("gfx_temp_c")),
                    soc_temp_c=_to_float(post.get("soc_temp_c")),
                    cpu_temp_c=_to_float(post.get("cpu_temp_c")),
                    vcn_decodes_delta=_to_int(wd.get("vcn_decodes_delta")),
                    bit_exact=_compat_status_bit_exact(status),
                    status=status,
                    notes=str(c.get("title") or ""),
                    decode_ms=_to_float(metrics.get("decode_ms")),
                    pixel_format=str(metrics.get("pixel_format") or ""),
                    refs=_to_int(metrics.get("refs")),
                    gpuvm_enabled=_to_bool(post.get("vcn_gpuvm") if "vcn_gpuvm" in post else metrics.get("gpuvm_enabled")),
                    vcn_errors_delta=_to_int(wd_faults.get("debug.phx_vcn_errors")),
                    vcn_resets_delta=_to_int(wd_faults.get("debug.phx_vcn_resets")),
                    bo_drain=_to_int(metrics.get("bo_drain")),
                )
            )

    if not saw_watchdog:
        # Preserve None for unknown fault deltas when no watchdog ran (e.g., dry-run).
        fault_deltas = {k: None for k in FAULT_SYSCTLS}

    zc_hit_rate: float | None = None
    if zc_enabled_flag == 1 and saw_zc_flips and zc_flips_total > 0:
        zc_hit_rate = 100.0

    desktop = DesktopSmoothnessMetrics(
        refresh_hz=120.0 if saw_zc_flips else None,
        zc_hit_rate_pct=zc_hit_rate,
        zc_flips=zc_flips_total if saw_zc_flips else None,
        zc_fallbacks=0 if (zc_enabled_flag == 1 and saw_zc_flips) else None,
        windowserver_pid_stable=ws_stable,
        fault_deltas=fault_deltas,
    )

    return BenchmarkSnapshot(
        release=release,
        source_format="compat-matrix",
        source_label=source_label,
        timestamp_utc=ts,
        macos_version=macos_ver,
        kext_build=kext_build,
        wave32_interlock=raw.get("wave32_interlock_valid") if isinstance(raw.get("wave32_interlock_valid"), bool) else True,
        backends=tuple(backends),
        media=tuple(media),
        desktop=desktop,
        notes=f"Ingested from nullarc_compat_matrix ({raw.get('mode', 'unknown')}, suite={raw.get('suite', 'all')})",
        g1_scenes=tuple(g1_scenes),
        mode=str(raw.get("mode") or "live"),
    )


def _ingest_nullarc_bench(raw: Mapping[str, Any], *, source_label: str, release_override: str | None = None) -> BenchmarkSnapshot:
    res = raw.get("results") if isinstance(raw.get("results"), Mapping) else {}
    release = release_override or str(raw.get("release") or source_label)
    ts = str(raw.get("generated_utc") or "")
    macos = str(res.get("env.macos") or "")
    kext_build = _to_int(res.get("env.kext_build"))
    wave = _to_int(res.get("env.nvmtl_wave"))

    backends: list[BackendBenchEntry] = []
    # IOSurface commit latency under relaxed vs strict_sync (if present).
    relaxed_p50 = _to_float(res.get("surface.relaxed_commit_p50_us"))
    if relaxed_p50 is not None:
        backends.append(
            BackendBenchEntry(
                workload="iosurface_commit_relaxed",
                backend="radv",
                category="render",
                latency_ms=round(relaxed_p50 / 1000.0, 4),
                us_per_cb=relaxed_p50,
                bit_exact=True,
                status="PASS",
                notes="nullarc_bench.sh surface_commit_bench relaxed p50",
            )
        )

    media: list[MediaBenchEntry] = []
    vcn_pass = _to_int(res.get("vcn.pass_lines"))
    vcn_fail = _to_int(res.get("vcn.fail_lines"))
    if vcn_pass is not None:
        apu_mw = _to_float(res.get("telemetry.apu_mw"))
        gfx_temp_raw = _to_float(res.get("telemetry.gfx_temp_mc"))
        # Note: debug.phx_pm_gfx_temp is centi-deg C (e.g., 3937 -> 39.37 C).
        gfx_temp_c = round(gfx_temp_raw / 100.0, 2) if (gfx_temp_raw is not None and gfx_temp_raw > 200) else gfx_temp_raw
        media.append(
            MediaBenchEntry(
                workload="vcn_402_suite_1080p",
                codec="H.264/HEVC/AV1",
                resolution="1080p",
                stapm_watts=round(apu_mw / 1000.0, 2) if apu_mw is not None else None,
                gfx_temp_c=gfx_temp_c,
                bit_exact=(vcn_fail == 0),
                status="PASS" if (vcn_fail == 0) else "FAIL",
                notes=f"vcn_pass={vcn_pass}, vcn_fail={vcn_fail}",
                gpuvm_enabled=_to_bool(res.get("vcn.gpuvm_enabled")),
                vcn_errors_delta=_to_int(res.get("vcn.errors_delta")),
                vcn_resets_delta=_to_int(res.get("vcn.resets_delta")),
                bo_drain=_to_int(res.get("vcn.bo_drain")),
            )
        )

    # Wave 6 VCN 4K GPUVM per-codec rows (vcn4k.<slug>.<field>).
    vcn_meta = {
        "decodes_delta": _to_int(res.get("vcn.decodes_delta")),
        "errors_delta": _to_int(res.get("vcn.errors_delta")),
        "resets_delta": _to_int(res.get("vcn.resets_delta")),
        "bo_drain": _to_int(res.get("vcn.bo_drain")),
        "gpuvm_enabled": _to_bool(res.get("vcn.gpuvm_enabled")),
    }
    vcn4k_groups: dict[str, dict[str, Any]] = {}
    for k, v in res.items():
        key = str(k)
        if key.startswith("vcn4k."):
            rest = key[len("vcn4k."):]
            if "." in rest:
                slug, field = rest.split(".", 1)
                vcn4k_groups.setdefault(slug, {})[field] = v
    for slug, grp in sorted(vcn4k_groups.items()):
        if str(grp.get("skipped") or "").strip():
            continue
        d = dict(grp)
        d.setdefault("workload", slug)
        for mk in ("decodes_delta", "errors_delta", "resets_delta", "bo_drain"):
            if d.get(mk) is None and vcn_meta.get(mk) is not None:
                d[mk] = vcn_meta[mk]
        if d.get("gpuvm_enabled") is None and vcn_meta.get("gpuvm_enabled") is not None:
            d["gpuvm_enabled"] = vcn_meta["gpuvm_enabled"]
        if d.get("status") is None:
            d["status"] = "PASS"
        media.append(_vcn_entry_from_dict(d))

    # Wave 6 Native Render G1 flat keys: g1.<scene>.r<N>.<field>.
    g1_groups: dict[str, dict[int, dict[str, Any]]] = {}
    for k, v in res.items():
        key = str(k)
        if not key.startswith("g1."):
            continue
        rest = key[3:]
        m = re.match(r"(ws-[a-z0-9-]+)(?:\.r(?:un)?\.?(\d+))?\.([a-z0-9_]+)$", rest)
        if not m:
            continue
        scene, run_s, field = m.group(1), m.group(2), m.group(3)
        run_no = int(run_s) if run_s else 1
        g1_groups.setdefault(scene, {}).setdefault(run_no, {})[field] = v
    g1_scenes: list[RenderG1SceneResult] = []
    for scene in G1_SCENES:
        if scene not in g1_groups:
            continue
        for run_no in sorted(g1_groups[scene]):
            d = dict(g1_groups[scene][run_no])
            item: dict[str, Any] = {"scene": scene, "run": run_no}
            item.update(d)
            if "pass" in d or "passed" in d:
                item["status"] = "PASS" if _to_bool(d.get("pass", d.get("passed"))) else "FAIL"
            elif "status" not in d:
                item["status"] = "PASS"
            if "pad" in d and "pad_bytes" not in d:
                item["pad_bytes"] = d["pad"]
            if "corrupt" in d and "pad_corruptions" not in d:
                item["pad_corruptions"] = d["corrupt"]
            if "ib" in d and "ib_dwords" not in d:
                item["ib_dwords"] = d["ib"]
            if "dry_run" not in d and str(raw.get("mode") or "").lower() == "dry-run":
                item["dry_run"] = True
            g1_scenes.append(_g1_result_from_dict(item))

    # Wave 6 P3B native blit suite keys (blit.* / blit.case.*).
    blit_suite: BlitSuiteReport | None = None
    blit_case_map: dict[str, bool | None] = {}
    for k, v in res.items():
        key = str(k)
        if key.startswith("blit.case."):
            blit_case_map[key[len("blit.case."):]] = _to_bool(v)
    for canonical in BLIT_SUITE_CASES:
        for alias in (f"blit.{canonical}", f"blit.test.{canonical}"):
            if alias in res and canonical not in blit_case_map:
                blit_case_map[canonical] = _to_bool(res[alias])
    has_blit = bool(blit_case_map) or any(
        str(k).startswith(
            (
                "blit.tests_",
                "blit.status",
                "blit.native_latency",
                "blit.radv_latency",
                "blit.throughput",
                "blit.all_pass",
            )
        )
        for k in res
    )
    if has_blit and not str(res.get("blit.skipped") or "").strip():
        if not blit_case_map and _to_int(res.get("blit.tests_passed")) is not None:
            n = _to_int(res.get("blit.tests_passed")) or 0
            for idx, c in enumerate(BLIT_SUITE_CASES):
                blit_case_map[c] = idx < n
        blit_status = str(res.get("blit.status") or "PASS").upper()
        if blit_case_map and any(v is False for v in blit_case_map.values()):
            blit_status = "FAIL"
        blit_suite = _blit_report_from_dict(
            {
                "cases": blit_case_map,
                "tests_total": _to_int(res.get("blit.tests_total")) or 7,
                "native_latency_ms": res.get("blit.native_latency_ms"),
                "radv_latency_ms": res.get("blit.radv_latency_ms"),
                "throughput_mib_s": res.get("blit.throughput_mib_s"),
                "status": blit_status,
                "notes": str(res.get("blit.notes") or ""),
            }
        )

    # Wave 6 Stage 3 AIR->NIR compute & opt-in 2D texture keys (air_nir.*).
    air_nir: AirNirReport | None = None
    air_signal_keys = [
        str(k)
        for k in res
        if str(k).startswith("air_nir.")
        and str(k)
        not in (
            "air_nir.available",
            "air_nir.dry_run",
            "air_nir.skipped",
            "air_nir.metal_air_tex_probe_available",
        )
    ]
    if air_signal_keys:
        tex_probe: list[AirNirTexKernelResult] = []
        for kernel in ("tex_copy_f32", "tex_sample_f32"):
            nat = _to_float(res.get(f"air_nir.{kernel}_native_ms", res.get(f"air_nir.{kernel}.native_ms")))
            rad = _to_float(res.get(f"air_nir.{kernel}_radv_ms", res.get(f"air_nir.{kernel}.radv_ms")))
            be = _to_bool(res.get(f"air_nir.{kernel}_bit_exact", res.get(f"air_nir.{kernel}.bit_exact")))
            st = res.get(f"air_nir.{kernel}_status", res.get(f"air_nir.{kernel}.status"))
            if nat is not None or rad is not None or be is not None or st is not None:
                tex_probe.append(
                    AirNirTexKernelResult(
                        kernel=kernel,
                        native_ms=nat,
                        radv_ms=rad,
                        bit_exact=be,
                        status=str(st or "PASS").upper(),
                    )
                )
        air_nir = _air_nir_from_dict(
            {
                "radv_compute_ms": res.get("air_nir.radv_compute_ms"),
                "native_compute_ms": res.get("air_nir.native_compute_ms"),
                "native_air_nir_ms": res.get("air_nir.native_air_nir_ms"),
                "attempts": res.get("air_nir.attempts"),
                "hits": res.get("air_nir.hits"),
                "fallbacks": res.get("air_nir.fallbacks"),
                "compile_failures": res.get("air_nir.compile_failures"),
                "crashes": res.get("air_nir.crashes"),
                "pure_buffer_covered": res.get("air_nir.pure_buffer_covered"),
                "pure_buffer_total": res.get("air_nir.pure_buffer_total"),
                "pure_buffer_overall_covered": res.get("air_nir.pure_buffer_overall_covered"),
                "pure_buffer_overall_total": res.get("air_nir.pure_buffer_overall_total"),
                "tex_opt_in_enabled": res.get("air_nir.tex_opt_in_enabled"),
                "tex_covered": res.get("air_nir.tex_covered"),
                "tex_total": res.get("air_nir.tex_total"),
                "tex_probe": tex_probe,
                "status": res.get("air_nir.status") or "PASS",
                "notes": str(res.get("air_nir.notes") or ""),
            }
        )
        radv_c = _to_float(res.get("air_nir.radv_compute_ms"))
        nat_c = _to_float(res.get("air_nir.native_compute_ms"))
        air_c = _to_float(res.get("air_nir.native_air_nir_ms"))
        if radv_c is not None:
            backends.append(
                BackendBenchEntry(
                    workload="compute_dispatch",
                    backend="radv",
                    category="compute",
                    latency_ms=radv_c,
                    bit_exact=True,
                    status="PASS",
                    notes="nullarc_bench air_nir",
                )
            )
            if nat_c is not None:
                backends.append(
                    BackendBenchEntry(
                        workload="compute_dispatch",
                        backend="native_compute_spirv",
                        category="compute",
                        latency_ms=nat_c,
                        bit_exact=True,
                        status="PASS",
                        notes="nullarc_bench air_nir",
                    )
                )
            if air_c is not None:
                backends.append(
                    BackendBenchEntry(
                        workload="compute_dispatch",
                        backend="native_compute_air_nir",
                        category="compute",
                        latency_ms=air_c,
                        bit_exact=True,
                        status="PASS",
                        notes="nullarc_bench air_nir",
                    )
                )
        for k in tex_probe:
            if k.radv_ms is not None:
                backends.append(
                    BackendBenchEntry(
                        workload=k.kernel,
                        backend="radv",
                        category="compute",
                        latency_ms=k.radv_ms,
                        bit_exact=k.bit_exact,
                        status=bool_to_status(k.bit_exact),
                        notes="metal_air_tex_probe",
                    )
                )
            if k.native_ms is not None:
                backends.append(
                    BackendBenchEntry(
                        workload=k.kernel,
                        backend="native_compute_air_nir_tex",
                        category="compute",
                        latency_ms=k.native_ms,
                        bit_exact=k.bit_exact,
                        status=bool_to_status(k.bit_exact),
                        notes="metal_air_tex_probe",
                    )
                )

    # Wave 6 GPU sensors (SMCPhxSensor TG0D/PCPG + IOAccelerator + telemetry.*).
    sensor_map: dict[str, Any] = {}
    for k, v in res.items():
        key = str(k)
        if key.startswith("sensors."):
            sensor_map[key[len("sensors."):]] = v
        elif key.startswith("telemetry."):
            sensor_map[key] = v
    sensors = _sensors_from_dict(sensor_map) if sensor_map else None

    zc_flips = _to_int(res.get("display.zc_flips"))
    zc_presented = _to_int(res.get("display.zc_presented"))
    zc_fallbacks = _to_int(res.get("display.zc_fallbacks"))
    zc_hit_rate: float | None = None
    if zc_presented is not None and zc_fallbacks is not None and (zc_presented + zc_fallbacks) > 0:
        zc_hit_rate = round((zc_presented / (zc_presented + zc_fallbacks)) * 100.0, 2)

    all_clean = _to_bool(res.get("gate.all_counters_unchanged"))
    fault_deltas: dict[str, int | None] = {}
    for k in FAULT_SYSCTLS:
        gate_key = f"gate.{k}"
        if gate_key in res:
            fault_deltas[k] = 1
        elif all_clean is True:
            fault_deltas[k] = 0
        else:
            fault_deltas[k] = None

    ws_before = res.get("env.windowserver_pid")
    ws_after = res.get("gate.windowserver_pid_after")
    ws_stable: bool | None = None
    if ws_before is not None and ws_after is not None:
        ws_stable = str(ws_before) == str(ws_after)

    desktop = DesktopSmoothnessMetrics(
        refresh_hz=_to_float(res.get("display.vbl_per_s")),
        zc_hit_rate_pct=zc_hit_rate,
        zc_flips=zc_flips,
        zc_fallbacks=zc_fallbacks,
        vbl_late_avg_us=_to_float(res.get("display.vbl_late_us_avg")),
        windowserver_pid_stable=ws_stable,
        fault_deltas=fault_deltas,
    )

    return BenchmarkSnapshot(
        release=release,
        source_format="nullarc-bench",
        source_label=source_label,
        timestamp_utc=ts,
        macos_version=macos,
        kext_build=kext_build,
        wave32_interlock=(wave == 32) if wave is not None else None,
        backends=tuple(backends),
        media=tuple(media),
        desktop=desktop,
        notes=f"Ingested from nullarc_bench.sh (mode={raw.get('mode', 'unknown')}, status={raw.get('status', 'unknown')})",
        g1_scenes=tuple(g1_scenes),
        blit_suite=blit_suite,
        air_nir=air_nir,
        sensors=sensors,
        mode=str(raw.get("mode") or "live"),
    )


def bool_to_status(val: bool | None) -> str:
    return "FAIL" if val is False else "PASS"


def _ingest_standard_snapshot(raw: Mapping[str, Any], *, source_label: str, release_override: str | None = None) -> BenchmarkSnapshot:
    release = release_override or str(raw.get("release") or raw.get("version") or source_label)
    ts = str(raw.get("timestamp_utc") or raw.get("generated_utc") or "")
    git_commit = str(raw.get("git_commit") or raw.get("commit") or "")
    hardware = str(raw.get("hardware") or "Radeon 780M (gfx1103)")
    macos_version = str(raw.get("macos_version") or "")
    kext_build = _to_int(raw.get("kext_build"))
    wave32 = _to_bool(raw.get("wave32_interlock"))

    backends: list[BackendBenchEntry] = []
    for item in (raw.get("backends") or raw.get("backend_benchmarks") or ()):
        if not isinstance(item, Mapping):
            continue
        backend = normalize_backend(str(item.get("backend") or "radv"))
        workload = str(item.get("workload") or item.get("name") or "unnamed")
        cat = str(item.get("category") or ("render" if "render" in backend else ("blit" if "blit" in backend else "compute")))
        backends.append(
            BackendBenchEntry(
                workload=workload,
                backend=backend,
                category=cat,
                latency_ms=_to_float(item.get("latency_ms")),
                us_per_cb=_to_float(item.get("us_per_cb")),
                throughput=_to_float(item.get("throughput")),
                throughput_unit=str(item.get("throughput_unit") or ""),
                bit_exact=_to_bool(item.get("bit_exact")),
                status=str(item.get("status") or "PASS"),
                notes=str(item.get("notes") or ""),
            )
        )

    media: list[MediaBenchEntry] = []
    for item in (raw.get("media") or raw.get("vcn_benchmarks") or ()):
        if not isinstance(item, Mapping):
            continue
        media.append(_vcn_entry_from_dict(item))

    g1_scenes: list[RenderG1SceneResult] = []
    g1_raw = raw.get("render_g1") if "render_g1" in raw else raw.get("g1")
    if g1_raw is None:
        g1_raw = raw.get("g1_scenes")
    if isinstance(g1_raw, str):
        g1_scenes.extend(parse_g1_report_text(g1_raw, source_label=source_label))
    elif isinstance(g1_raw, (list, Mapping)):
        _flatten_g1_json(g1_raw, g1_scenes)
        g1_scenes.sort(key=lambda r: (G1_SCENES.index(r.scene) if r.scene in G1_SCENES else 99, r.scene, r.run))

    g1_metal_scenes: list[RenderG1MetalSceneResult] = []
    g1m_raw = raw.get("g1_metal_scenes") if "g1_metal_scenes" in raw else raw.get("render_g1_metal")
    if isinstance(g1m_raw, str):
        g1_metal_scenes.extend(parse_g1_metal_report_text(g1m_raw, source_label=source_label))
    elif isinstance(g1m_raw, list):
        g1_metal_scenes.extend(_g1_metal_result_from_dict(x) for x in g1m_raw if isinstance(x, Mapping))
    elif isinstance(g1m_raw, Mapping):
        for x in (g1m_raw.get("scenes") or ()):
            if isinstance(x, Mapping):
                g1_metal_scenes.append(_g1_metal_result_from_dict(x))

    g2_scenes: list[RenderG2SceneResult] = []
    g2_raw = raw.get("g2_scenes") if "g2_scenes" in raw else raw.get("render_g2")
    if isinstance(g2_raw, str):
        g2_scenes.extend(parse_g2_report_text(g2_raw, source_label=source_label))
    elif isinstance(g2_raw, list):
        g2_scenes.extend(_g2_result_from_dict(x) for x in g2_raw if isinstance(x, Mapping))
    elif isinstance(g2_raw, Mapping):
        for x in (g2_raw.get("scenes") or ()):
            if isinstance(x, Mapping):
                g2_scenes.append(_g2_result_from_dict(x))

    tess_gate: TessellationSafetyGateReport | None = None
    tg_raw = raw.get("tess_gate") if "tess_gate" in raw else raw.get("tessellation_gate")
    if isinstance(tg_raw, Mapping):
        tess_gate = _tess_gate_from_dict(tg_raw)
    elif isinstance(tg_raw, str):
        tess_gate = parse_tess_gate_report_text(tg_raw, source_label=source_label)

    blit_suite: BlitSuiteReport | None = None
    blit_raw = raw.get("blit_suite") if "blit_suite" in raw else raw.get("blit")
    if isinstance(blit_raw, Mapping):
        blit_suite = _blit_report_from_dict(blit_raw)
    elif isinstance(blit_raw, str):
        blit_suite = parse_blit_report_text(blit_raw, source_label=source_label)

    air_nir: AirNirReport | None = None
    air_raw = raw.get("air_nir") if "air_nir" in raw else raw.get("air_nir_tex")
    if isinstance(air_raw, Mapping):
        air_nir = _air_nir_from_dict(air_raw)
    elif isinstance(air_raw, str):
        air_nir = parse_air_nir_report_text(air_raw, source_label=source_label)

    sensors: GpuSensorTelemetry | None = None
    sensors_raw = raw.get("sensors") if "sensors" in raw else raw.get("gpu_sensors")
    if sensors_raw is None:
        sensors_raw = raw.get("telemetry")
    if isinstance(sensors_raw, Mapping):
        sensors = _sensors_from_dict(sensors_raw)
    elif isinstance(sensors_raw, str):
        sensors = parse_sensors_text(sensors_raw, source_label=source_label)

    desk_raw = raw.get("desktop") or raw.get("windowserver") or {}
    if not isinstance(desk_raw, Mapping):
        desk_raw = {}

    raw_faults = desk_raw.get("fault_deltas") or raw.get("fault_deltas") or {}
    fault_deltas: dict[str, int | None] = {}
    if isinstance(raw_faults, Mapping):
        for k in FAULT_SYSCTLS:
            fault_deltas[k] = _to_int(raw_faults.get(k))
        for k, v in raw_faults.items():
            if k not in FAULT_SYSCTLS:
                fault_deltas[str(k)] = _to_int(v)
    else:
        fault_deltas = {k: None for k in FAULT_SYSCTLS}

    zc_flips = _to_int(desk_raw.get("zc_flips"))
    zc_fallbacks = _to_int(desk_raw.get("zc_fallbacks"))
    zc_hit_rate = _to_float(desk_raw.get("zc_hit_rate_pct"))
    if zc_hit_rate is None and zc_flips is not None and zc_fallbacks is not None and (zc_flips + zc_fallbacks) > 0:
        zc_hit_rate = round((zc_flips / (zc_flips + zc_fallbacks)) * 100.0, 2)

    desktop = DesktopSmoothnessMetrics(
        refresh_hz=_to_float(desk_raw.get("refresh_hz")),
        p50_frame_ms=_to_float(desk_raw.get("p50_frame_ms")),
        p95_frame_ms=_to_float(desk_raw.get("p95_frame_ms")),
        p99_frame_ms=_to_float(desk_raw.get("p99_frame_ms")),
        zc_hit_rate_pct=zc_hit_rate,
        zc_flips=zc_flips,
        zc_fallbacks=zc_fallbacks,
        vbl_late_avg_us=_to_float(desk_raw.get("vbl_late_avg_us")),
        windowserver_pid_stable=_to_bool(desk_raw.get("windowserver_pid_stable")),
        fault_deltas=fault_deltas,
    )

    return BenchmarkSnapshot(
        release=release,
        source_format="benchmark-snapshot",
        source_label=source_label,
        timestamp_utc=ts,
        git_commit=git_commit,
        hardware=hardware,
        macos_version=macos_version,
        kext_build=kext_build,
        wave32_interlock=wave32,
        backends=tuple(backends),
        media=tuple(media),
        desktop=desktop,
        notes=str(raw.get("notes") or ""),
        g1_scenes=tuple(g1_scenes),
        g1_metal_scenes=tuple(g1_metal_scenes),
        g2_scenes=tuple(g2_scenes),
        tess_gate=tess_gate,
        blit_suite=blit_suite,
        air_nir=air_nir,
        sensors=sensors,
        mode=str(raw.get("mode") or "live"),
    )


def ingest_json_payload(
    raw: Mapping[str, Any],
    *,
    source_label: str = "input",
    release_override: str | None = None,
    validate: bool = True,
) -> BenchmarkSnapshot:
    """Auto-detect input JSON schema and normalize into a BenchmarkSnapshot."""
    if validate:
        errors = validate_benchmark_payload(raw)
        if errors:
            raise ValueError("schema validation failed: " + "; ".join(errors[:8]))
    schema = str(raw.get("schema") or "")
    tool = str(raw.get("tool") or "")
    if schema.startswith("nullarc-compat-matrix/") or ("cases" in raw and "mode" in raw and "watchdog_contract" in raw or ("cases" in raw and "counts" in raw)):
        return _ingest_compat_matrix(raw, source_label=source_label, release_override=release_override)
    if tool == "nullarc_bench" or (isinstance(raw.get("results"), Mapping) and any(str(k).startswith(("display.", "vcn.", "surface.", "gate.")) for k in raw.get("results", {}))):
        return _ingest_nullarc_bench(raw, source_label=source_label, release_override=release_override)
    return _ingest_standard_snapshot(raw, source_label=source_label, release_override=release_override)


def load_snapshot_file(path: str | pathlib.Path, *, release_override: str | None = None) -> BenchmarkSnapshot:
    p = pathlib.Path(path)
    raw = json.loads(p.read_text(encoding="utf-8"))
    if not isinstance(raw, Mapping):
        raise ValueError(f"Expected JSON object in {p.name}")
    # Never leak full local directory path into source_label; use stem only.
    return ingest_json_payload(raw, source_label=p.stem, release_override=release_override)


# --------------------------------------------------------------------------- #
# Aggregation, Speedup Math & Release-over-Release Regression Analysis
# --------------------------------------------------------------------------- #

@dataclasses.dataclass(frozen=True)
class BackendComparisonRow:
    release: str
    workload: str
    category: str
    backend: str
    backend_label: str
    latency_ms: float | None
    us_per_cb: float | None
    speedup_vs_radv: float | None
    bit_exact: bool | None
    status: str
    notes: str = ""

    def to_dict(self) -> dict[str, Any]:
        return dataclasses.asdict(self)


@dataclasses.dataclass(frozen=True)
class RegressionFinding:
    severity: str  # "FAIL" | "WARN"
    category: str  # "fault_drift" | "windowserver_pid" | "backend_latency" | "media_fps" | "desktop_p99" | "bit_exact"
    metric: str
    baseline_release: str
    candidate_release: str
    baseline_value: str
    candidate_value: str
    delta_pct: float | None
    message: str

    def to_dict(self) -> dict[str, Any]:
        return dataclasses.asdict(self)


@dataclasses.dataclass(frozen=True)
class DashboardReport:
    schema: str
    generated_utc: str
    releases: tuple[str, ...]
    snapshots: tuple[BenchmarkSnapshot, ...]
    backend_rows: tuple[BackendComparisonRow, ...]
    media_rows: tuple[dict[str, Any], ...]
    desktop_rows: tuple[dict[str, Any], ...]
    regression_threshold_pct: float | None
    regressions: tuple[RegressionFinding, ...]
    has_any_fault_drift: bool
    passed: bool
    g1_rows: tuple[dict[str, Any], ...] = ()
    g1_run_rows: tuple[dict[str, Any], ...] = ()
    g1_metal_rows: tuple[dict[str, Any], ...] = ()
    g2_rows: tuple[dict[str, Any], ...] = ()
    tess_gate_rows: tuple[dict[str, Any], ...] = ()
    blit_rows: tuple[dict[str, Any], ...] = ()
    air_nir_rows: tuple[dict[str, Any], ...] = ()
    sensor_rows: tuple[dict[str, Any], ...] = ()
    release_notes_rows: tuple[dict[str, Any], ...] = ()

    def to_dict(self) -> dict[str, Any]:
        return {
            "schema": self.schema,
            "generated_utc": self.generated_utc,
            "releases": list(self.releases),
            "snapshots": [s.to_dict() for s in self.snapshots],
            "backend_rows": [r.to_dict() for r in self.backend_rows],
            "media_rows": list(self.media_rows),
            "desktop_rows": list(self.desktop_rows),
            "g1_rows": list(self.g1_rows),
            "g1_run_rows": list(self.g1_run_rows),
            "g1_metal_rows": list(self.g1_metal_rows),
            "g2_rows": list(self.g2_rows),
            "tess_gate_rows": list(self.tess_gate_rows),
            "blit_rows": list(self.blit_rows),
            "air_nir_rows": list(self.air_nir_rows),
            "sensor_rows": list(self.sensor_rows),
            "release_notes_rows": list(self.release_notes_rows),
            "regression_threshold_pct": self.regression_threshold_pct,
            "regressions": [r.to_dict() for r in self.regressions],
            "has_any_fault_drift": self.has_any_fault_drift,
            "passed": self.passed,
        }


def compute_speedup(baseline_ms: float | None, candidate_ms: float | None) -> float | None:
    """Compute speedup ratio (baseline / candidate). >1.0x means candidate is faster."""
    if baseline_ms is None or candidate_ms is None:
        return None
    if baseline_ms <= 0.0 or candidate_ms <= 0.0:
        return None
    return round(baseline_ms / candidate_ms, 3)


def _metric_delta_pct(baseline: float, candidate: float) -> float:
    """Return percentage change ((candidate - baseline) / baseline) * 100."""
    return round(((candidate - baseline) / baseline) * 100.0, 2)


def _build_release_notes_rows(
    snaps: Sequence[BenchmarkSnapshot],
    backend_rows: Sequence[BackendComparisonRow],
    media_rows: Sequence[Mapping[str, Any]],
    g1_rows: Sequence[Mapping[str, Any]],
    blit_rows: Sequence[Mapping[str, Any]],
    air_nir_rows: Sequence[Mapping[str, Any]],
) -> list[dict[str, Any]]:
    rows: list[dict[str, Any]] = []
    for snap in snaps:
        rel = snap.release
        by_wl: dict[str, dict[str, BackendComparisonRow]] = {}
        for r in backend_rows:
            if r.release == rel:
                by_wl.setdefault(r.workload, {})[r.backend] = r
        native_priority = ("native_compute_air_nir_tex", "native_compute_air_nir", "native_compute_spirv")

        # Compute rows (RADV vs best native backend).
        for wl in sorted(by_wl):
            bmap = by_wl[wl]
            if "radv" not in bmap or bmap["radv"].category != "compute":
                continue
            nat_b = next((b for b in native_priority if b in bmap), None)
            if nat_b is None:
                continue
            rad = bmap["radv"]
            nat = bmap[nat_b]
            rows.append(
                {
                    "release": rel,
                    "subsystem": "Compute",
                    "workload": wl,
                    "radv_baseline": f"{rad.latency_ms:.3f} ms" if rad.latency_ms is not None else "-",
                    "native": f"{nat.latency_ms:.3f} ms" if nat.latency_ms is not None else "-",
                    "speedup_or_delta": f"{nat.speedup_vs_radv:.2f}x" if nat.speedup_vs_radv is not None else "-",
                    "parity": "bit-exact" if nat.bit_exact else ("MISMATCH" if nat.bit_exact is False else "-"),
                    "status": nat.status,
                    "radv_ms": rad.latency_ms,
                    "native_ms": nat.latency_ms,
                    "speedup": nat.speedup_vs_radv,
                }
            )

        # Blit rows from backend comparison.
        blit_added = False
        for wl in sorted(by_wl):
            bmap = by_wl[wl]
            if "radv" in bmap and "native_blit" in bmap and bmap["radv"].category == "blit":
                rad = bmap["radv"]
                nat = bmap["native_blit"]
                rows.append(
                    {
                        "release": rel,
                        "subsystem": "Blit",
                        "workload": wl,
                        "radv_baseline": f"{rad.latency_ms:.3f} ms" if rad.latency_ms is not None else "-",
                        "native": f"{nat.latency_ms:.3f} ms" if nat.latency_ms is not None else "-",
                        "speedup_or_delta": f"{nat.speedup_vs_radv:.2f}x" if nat.speedup_vs_radv is not None else "-",
                        "parity": "bit-exact" if nat.bit_exact else ("MISMATCH" if nat.bit_exact is False else "-"),
                        "status": nat.status,
                        "radv_ms": rad.latency_ms,
                        "native_ms": nat.latency_ms,
                        "speedup": nat.speedup_vs_radv,
                    }
                )
                blit_added = True
        for b in blit_rows:
            if b.get("release") != rel or blit_added:
                continue
            nat_ms = b.get("native_latency_ms")
            rad_ms = b.get("radv_latency_ms")
            sp = b.get("native_speedup_vs_radv")
            rows.append(
                {
                    "release": rel,
                    "subsystem": "Blit",
                    "workload": "p3b_native_blit_7of7",
                    "radv_baseline": f"{rad_ms:.3f} ms" if rad_ms is not None else "RADV baseline",
                    "native": f"{nat_ms:.3f} ms" if nat_ms is not None else f"{b.get('tests_passed', 0)}/{b.get('tests_total', 7)} PASS",
                    "speedup_or_delta": f"{sp:.2f}x" if sp is not None else f"{b.get('tests_passed', 0)}/{b.get('tests_total', 7)} PASS",
                    "parity": "7/7 PASS" if b.get("all_pass") else "FAIL",
                    "status": b.get("status", "PASS"),
                    "radv_ms": rad_ms,
                    "native_ms": nat_ms,
                    "speedup": sp,
                }
            )
            blit_added = True

        # Render G1 rows (per compositor scene).
        g1_by_scene = {g["scene"]: g for g in g1_rows if g.get("release") == rel}
        for scene in G1_SCENES:
            if scene not in g1_by_scene:
                continue
            g = g1_by_scene[scene]
            bmap = by_wl.get(scene, {})
            rad = bmap.get("radv")
            rad_ms = rad.latency_ms if rad is not None else None
            nat_ms = g.get("gpu_ms_median")
            sp = compute_speedup(rad_ms, nat_ms) if rad_ms is not None else None
            pad_cor = g.get("pad_corruptions")
            parity = "exact + 0 pad corrupt" if pad_cor == 0 and g.get("fence_ok") is not False else (
                f"pad_corrupt={pad_cor}" if pad_cor is not None else "pixel-checked"
            )
            rows.append(
                {
                    "release": rel,
                    "subsystem": "Render G1",
                    "workload": scene,
                    "radv_baseline": f"{rad_ms:.3f} ms" if rad_ms is not None else "-",
                    "native": f"{nat_ms:.3f} ms" if nat_ms is not None else "-",
                    "speedup_or_delta": f"{sp:.2f}x" if sp is not None else "-",
                    "parity": parity,
                    "status": g.get("status", "PASS"),
                    "radv_ms": rad_ms,
                    "native_ms": nat_ms,
                    "speedup": sp,
                }
            )

        # AIR->NIR coverage row.
        for a in air_nir_rows:
            if a.get("release") != rel:
                continue
            pb = a.get("pure_buffer_self_contained_pct")
            tx = a.get("tex_coverage_pct")
            hit = a.get("hit_rate_pct")
            rows.append(
                {
                    "release": rel,
                    "subsystem": "AIR->NIR",
                    "workload": "corpus + 2d_tex_opt_in",
                    "radv_baseline": f"{a.get('radv_compute_ms'):.3f} ms" if a.get("radv_compute_ms") is not None else "-",
                    "native": (
                        f"{a.get('native_air_nir_ms'):.3f} ms" if a.get("native_air_nir_ms") is not None
                        else (f"{a.get('native_compute_ms'):.3f} ms" if a.get("native_compute_ms") is not None else "-")
                    ),
                    "speedup_or_delta": (
                        f"{a.get('native_speedup_vs_radv'):.2f}x" if a.get("native_speedup_vs_radv") is not None else "-"
                    ),
                    "parity": (
                        f"PB {pb:.1f}% / TEX {tx:.1f}%" if pb is not None and tx is not None else
                        (f"PB {pb:.1f}%" if pb is not None else "-")
                    ),
                    "status": a.get("status", "PASS"),
                    "hit_rate_pct": hit,
                    "compile_failures": a.get("compile_failures"),
                }
            )

        # VCN 4K / AV1 rows.
        for m in media_rows:
            if m.get("release") != rel:
                continue
            codec = str(m.get("codec") or "")
            res = str(m.get("resolution") or "")
            if not ("4K" in res or "4k" in str(m.get("workload") or "").lower() or "av1" in codec.lower()):
                continue
            fps = m.get("decode_fps")
            ms = m.get("computed_decode_ms")
            hw = f"{m.get('cpu_pct_hw'):.1f}% CPU" if m.get("cpu_pct_hw") is not None else "-"
            sw = f"{m.get('cpu_pct_sw'):.1f}% CPU" if m.get("cpu_pct_sw") is not None else None
            nat_txt = f"{fps:.1f} fps" if fps is not None else "-"
            if ms is not None:
                nat_txt += f" ({ms:.2f} ms)"
            if hw != "-":
                nat_txt += f", {hw}"
            red = m.get("computed_cpu_reduction_pct")
            rows.append(
                {
                    "release": rel,
                    "subsystem": "VCN 4.0.2",
                    "workload": f"{codec} {res}".strip(),
                    "radv_baseline": f"SW decode {sw}" if sw is not None else "SW decode baseline",
                    "native": nat_txt,
                    "speedup_or_delta": f"-{red:.1f}% CPU" if red is not None else "-",
                    "parity": (
                        f"BO drain={m.get('bo_drain')}"
                        if m.get("bo_drain") is not None
                        else (
                            "skipped"
                            if str(m.get("status") or "").upper() in ("SKIPPED", "PLANNED")
                            else ("bit-exact" if m.get("bit_exact") else "checked")
                        )
                    ),
                    "status": m.get("status", "PASS"),
                    "decode_fps": fps,
                    "decode_ms": ms,
                    "pixel_format": m.get("pixel_format", ""),
                    "refs": m.get("refs"),
                }
            )
    return rows


def aggregate_dashboard(
    snapshots: Sequence[BenchmarkSnapshot],
    *,
    fail_on_regression_pct: float | None = None,
    generated_utc: str | None = None,
) -> DashboardReport:
    """Aggregate normalized snapshots, compute RADV speedups, and evaluate regressions."""
    if not snapshots:
        raise ValueError("At least one benchmark snapshot is required.")

    snaps = tuple(snapshots)
    releases = tuple(s.release for s in snaps)

    # 1. Backend comparison rows + speedup vs RADV within each (release, workload).
    backend_rows: list[BackendComparisonRow] = []
    for snap in snaps:
        radv_by_workload: dict[str, BackendBenchEntry] = {}
        for entry in snap.backends:
            if normalize_backend(entry.backend) == "radv":
                radv_by_workload[entry.workload] = entry

        ordered_entries = sorted(
            snap.backends,
            key=lambda e: (e.category, e.workload, backend_sort_key(e.backend)),
        )
        for entry in ordered_entries:
            canon = normalize_backend(entry.backend)
            ref = radv_by_workload.get(entry.workload)
            speedup: float | None = None
            if canon == "radv":
                speedup = 1.0 if (entry.latency_ms is not None or entry.us_per_cb is not None) else None
            elif ref is not None:
                if ref.latency_ms is not None and entry.latency_ms is not None:
                    speedup = compute_speedup(ref.latency_ms, entry.latency_ms)
                elif ref.us_per_cb is not None and entry.us_per_cb is not None:
                    speedup = compute_speedup(ref.us_per_cb, entry.us_per_cb)

            backend_rows.append(
                BackendComparisonRow(
                    release=snap.release,
                    workload=entry.workload,
                    category=entry.category,
                    backend=canon,
                    backend_label=backend_display_name(canon),
                    latency_ms=entry.latency_ms,
                    us_per_cb=entry.us_per_cb,
                    speedup_vs_radv=speedup,
                    bit_exact=entry.bit_exact,
                    status=entry.status,
                    notes=entry.notes,
                )
            )

    # 2. Media & power rows.
    media_rows: list[dict[str, Any]] = []
    for snap in snaps:
        for m in snap.media:
            row = m.to_dict()
            row["release"] = snap.release
            media_rows.append(row)

    # 3. Desktop smoothness & fault rows.
    desktop_rows: list[dict[str, Any]] = []
    has_any_fault_drift = False
    for snap in snaps:
        d = snap.desktop.to_dict()
        d["release"] = snap.release
        d["kext_build"] = snap.kext_build
        d["wave32_interlock"] = snap.wave32_interlock
        desktop_rows.append(d)
        if snap.desktop.has_fault_drift:
            has_any_fault_drift = True

    # 3b. Wave 4-6 structured report rows (G1, G1-Metal, G2, Tessellation Gate, Blit, AIR->NIR, sensors).
    g1_run_rows: list[dict[str, Any]] = []
    g1_rows: list[dict[str, Any]] = []
    g1_metal_rows: list[dict[str, Any]] = []
    g2_rows: list[dict[str, Any]] = []
    tess_gate_rows: list[dict[str, Any]] = []
    blit_rows: list[dict[str, Any]] = []
    air_nir_rows: list[dict[str, Any]] = []
    sensor_rows: list[dict[str, Any]] = []
    for snap in snaps:
        for r in snap.g1_scenes:
            d = r.to_dict()
            d["release"] = snap.release
            g1_run_rows.append(d)
        for s in summarize_g1_runs(snap.g1_scenes):
            d = s.to_dict()
            d["release"] = snap.release
            g1_rows.append(d)
        for gm in snap.g1_metal_scenes:
            d = gm.to_dict()
            d["release"] = snap.release
            g1_metal_rows.append(d)
        for g2 in snap.g2_scenes:
            d = g2.to_dict()
            d["release"] = snap.release
            g2_rows.append(d)
        if snap.tess_gate is not None:
            d = snap.tess_gate.to_dict()
            d["release"] = snap.release
            tess_gate_rows.append(d)
        if snap.blit_suite is not None:
            d = snap.blit_suite.to_dict()
            d["release"] = snap.release
            blit_rows.append(d)
        if snap.air_nir is not None:
            d = snap.air_nir.to_dict()
            d["release"] = snap.release
            air_nir_rows.append(d)
        if snap.sensors is not None:
            d = snap.sensors.to_dict()
            d["release"] = snap.release
            sensor_rows.append(d)

    # 4. Regression & stability gate evaluation.
    regressions: list[RegressionFinding] = []

    # 4a. Hard-flag any non-zero fault sysctl drift or WindowServer PID instability on ANY snapshot.
    for snap in snaps:
        d = snap.desktop
        for key in d.fault_drift_keys:
            val = d.fault_deltas.get(key)
            regressions.append(
                RegressionFinding(
                    severity="FAIL",
                    category="fault_drift",
                    metric=key,
                    baseline_release="0 (required)",
                    candidate_release=snap.release,
                    baseline_value="0",
                    candidate_value=f"{val:+d}" if isinstance(val, int) else str(val),
                    delta_pct=None,
                    message=f"Fault sysctl drift detected in {snap.release}: {key} delta={val:+d} (must be 0)",
                )
            )
        if d.windowserver_pid_stable is False:
            regressions.append(
                RegressionFinding(
                    severity="FAIL",
                    category="windowserver_pid",
                    metric="WindowServer PID",
                    baseline_release="stable",
                    candidate_release=snap.release,
                    baseline_value="unchanged",
                    candidate_value="CHANGED",
                    delta_pct=None,
                    message=f"WindowServer PID changed during {snap.release} run (compositor restart/crash)",
                )
            )
        # Hard-flag explicit bit-exactness failures.
        for b in snap.backends:
            if b.bit_exact is False or b.status.upper() in ("FAIL", "ABORTED"):
                regressions.append(
                    RegressionFinding(
                        severity="FAIL",
                        category="bit_exact",
                        metric=f"{b.workload} [{backend_display_name(b.backend)}]",
                        baseline_release="bit-exact",
                        candidate_release=snap.release,
                        baseline_value="PASS",
                        candidate_value=b.status,
                        delta_pct=None,
                        message=f"Correctness/status failure in {snap.release} for {b.workload} ({b.backend})",
                    )
                )

        # Wave 6: Native Render G1 scene correctness, OOB padding, fence, repeatability.
        for r in snap.g1_scenes:
            problems: list[str] = []
            if r.status.upper() != "PASS":
                problems.append(f"status={r.status}")
            if r.pad_corruptions not in (None, 0):
                problems.append(f"pad_corruptions={r.pad_corruptions}")
            if r.fence_ok is False:
                problems.append("fence=MISMATCH")
            if r.total_pixels is not None and r.within_tol_pixels is not None and r.within_tol_pixels != r.total_pixels:
                problems.append(f"within_tol {r.within_tol_pixels}/{r.total_pixels}")
            elif r.total_pixels is not None and r.exact_pixels is not None and r.within_tol_pixels is None and r.exact_pixels != r.total_pixels:
                problems.append(f"exact {r.exact_pixels}/{r.total_pixels}")
            if problems:
                regressions.append(
                    RegressionFinding(
                        severity="FAIL",
                        category="render_g1",
                        metric=f"{r.scene} run {r.run}",
                        baseline_release="pixel-exact + 0 pad corrupt + fence OK",
                        candidate_release=snap.release,
                        baseline_value="PASS",
                        candidate_value=", ".join(problems),
                        delta_pct=None,
                        message=f"Native Render G1 failure in {snap.release} ({r.scene} run {r.run}): {', '.join(problems)}",
                    )
                )
        g1_summaries = summarize_g1_runs(snap.g1_scenes)
        expected_scenes = {s for s in g1_summaries if s.scene in G1_SCENES}
        if snap.g1_scenes:
            if not all(r.dry_run for r in snap.g1_scenes) and len(snap.g1_scenes) < len(G1_SCENES) * G1_DEFAULT_RUNS:
                regressions.append(
                    RegressionFinding(
                        severity="WARN",
                        category="render_g1_repeatability",
                        metric="G1 3-run repeatability",
                        baseline_release=f"{len(G1_SCENES)} scenes x {G1_DEFAULT_RUNS} runs",
                        candidate_release=snap.release,
                        baseline_value=f"{len(G1_SCENES) * G1_DEFAULT_RUNS} runs",
                        candidate_value=f"{len(snap.g1_scenes)} runs",
                        delta_pct=None,
                        message=(
                            f"Native Render G1 snapshot {snap.release} has {len(snap.g1_scenes)} run rows "
                            f"(expected {len(G1_SCENES) * G1_DEFAULT_RUNS} for 4 scenes x 3 runs)"
                        ),
                    )
                )
            for s in g1_summaries:
                if s.repeatable is False:
                    regressions.append(
                        RegressionFinding(
                            severity="FAIL",
                            category="render_g1_repeatability",
                            metric=f"{s.scene} repeatability",
                            baseline_release="repeatable",
                            candidate_release=snap.release,
                            baseline_value="PASS",
                            candidate_value="NON-REPEATABLE",
                            delta_pct=None,
                            message=f"Native Render G1 scene {s.scene} was not repeatable across {s.runs} runs in {snap.release}",
                        )
                    )
            if expected_scenes and len(expected_scenes) < len(G1_SCENES):
                missing = sorted(set(G1_SCENES) - expected_scenes)
                regressions.append(
                    RegressionFinding(
                        severity="WARN",
                        category="render_g1_coverage",
                        metric="G1 scene coverage",
                        baseline_release="4/4 scenes",
                        candidate_release=snap.release,
                        baseline_value="4 scenes",
                        candidate_value=f"{len(expected_scenes)} scenes",
                        delta_pct=None,
                        message=f"Native Render G1 report for {snap.release} missing scenes: {', '.join(missing)}",
                    )
                )

        # Wave 6: P3B native blit 7/7 suite & cross-queue coherence.
        if snap.blit_suite is not None:
            bs = snap.blit_suite
            failed_cases = [c.name for c in bs.cases if c.passed is False]
            if failed_cases or bs.tests_passed < bs.tests_total or bs.status.upper() == "FAIL":
                regressions.append(
                    RegressionFinding(
                        severity="FAIL",
                        category="blit_suite",
                        metric="Native Blit P3B 7/7 suite",
                        baseline_release="7/7 PASS",
                        candidate_release=snap.release,
                        baseline_value=f"{bs.tests_total}/{bs.tests_total} PASS",
                        candidate_value=f"{bs.tests_passed}/{bs.tests_total} PASS" + (
                            f" (failed: {', '.join(failed_cases)})" if failed_cases else ""
                        ),
                        delta_pct=None,
                        message=(
                            f"P3B native blit suite incomplete/failed in {snap.release}: "
                            f"{bs.tests_passed}/{bs.tests_total} PASS"
                            + (f", failures={failed_cases}" if failed_cases else "")
                        ),
                    )
                )
            for required_case in ("blit_compute_blit", "fallback_unaligned_fill"):
                val = bs.case_map.get(required_case)
                if val is False:
                    regressions.append(
                        RegressionFinding(
                            severity="FAIL",
                            category="blit_coherence",
                            metric=f"blit case {required_case}",
                            baseline_release="PASS",
                            candidate_release=snap.release,
                            baseline_value="PASS",
                            candidate_value="FAIL",
                            delta_pct=None,
                            message=f"Required P3B blit case {required_case} failed in {snap.release}",
                        )
                    )

        # Wave 6: Stage 3 AIR->NIR compute & 2D texture gate.
        if snap.air_nir is not None:
            a = snap.air_nir
            if a.compile_failures is not None and a.compile_failures > 0:
                regressions.append(
                    RegressionFinding(
                        severity="FAIL",
                        category="air_nir",
                        metric="compile_failures",
                        baseline_release="0",
                        candidate_release=snap.release,
                        baseline_value="0",
                        candidate_value=str(a.compile_failures),
                        delta_pct=None,
                        message=f"AIR->NIR reported compile_failures={a.compile_failures} in {snap.release} (must be 0)",
                    )
                )
            if a.crashes is not None and a.crashes > 0:
                regressions.append(
                    RegressionFinding(
                        severity="FAIL",
                        category="air_nir",
                        metric="crashes",
                        baseline_release="0",
                        candidate_release=snap.release,
                        baseline_value="0",
                        candidate_value=str(a.crashes),
                        delta_pct=None,
                        message=f"AIR->NIR reported {a.crashes} crash(es) in {snap.release}",
                    )
                )
            if a.status.upper() == "FAIL":
                regressions.append(
                    RegressionFinding(
                        severity="FAIL",
                        category="air_nir",
                        metric="AIR->NIR status",
                        baseline_release="PASS",
                        candidate_release=snap.release,
                        baseline_value="PASS",
                        candidate_value="FAIL",
                        delta_pct=None,
                        message=f"AIR->NIR report status FAIL in {snap.release}",
                    )
                )
            for k in a.tex_probe:
                if k.bit_exact is False or k.status.upper() == "FAIL":
                    regressions.append(
                        RegressionFinding(
                            severity="FAIL",
                            category="air_nir_tex",
                            metric=f"metal_air_tex_probe {k.kernel}",
                            baseline_release="bit-exact",
                            candidate_release=snap.release,
                            baseline_value="PASS",
                            candidate_value=k.status,
                            delta_pct=None,
                            message=f"Opt-in 2D texture probe {k.kernel} failed in {snap.release}",
                        )
                    )

        # Wave 6 Final: Native Render G1 Metal opt-in probe (PR #127).
        for gm in snap.g1_metal_scenes:
            problems = []
            if gm.status.upper() != "PASS":
                problems.append(f"status={gm.status}")
            if gm.bit_exact is False:
                problems.append(f"exact={gm.exact_pixels}/{gm.pixels}")
            if problems:
                regressions.append(
                    RegressionFinding(
                        severity="FAIL",
                        category="render_g1_metal",
                        metric=f"G1 Metal {gm.scene} ({gm.mode})",
                        baseline_release="pixel-exact",
                        candidate_release=snap.release,
                        baseline_value="PASS",
                        candidate_value=", ".join(problems),
                        delta_pct=None,
                        message=f"Native Render G1 Metal probe failure in {snap.release} ({gm.scene}): {', '.join(problems)}",
                    )
                )

        # Wave 6 Final: Native Render G2 3D probes (PR #124 standalone + PR #129 Metal opt-in).
        for g2 in snap.g2_scenes:
            problems = []
            if g2.status.upper() != "PASS":
                problems.append(f"status={g2.status}")
            if g2.fence_ok is False:
                problems.append("fence=MISMATCH")
            if g2.depth_write_ok is False:
                problems.append("depth_write=MISSING")
            if g2.fail_closed_ok is False:
                problems.append("fail_closed=FAIL")
            if g2.total_pixels is not None and g2.within_tol_pixels is not None and g2.within_tol_pixels != g2.total_pixels:
                problems.append(f"within_tol={g2.within_tol_pixels}/{g2.total_pixels}")
            elif g2.total_pixels is not None and g2.exact_pixels is not None and g2.within_tol_pixels is None and g2.exact_pixels != g2.total_pixels:
                problems.append(f"exact={g2.exact_pixels}/{g2.total_pixels}")
            if problems:
                regressions.append(
                    RegressionFinding(
                        severity="FAIL",
                        category="render_g2",
                        metric=f"G2 {g2.probe} {g2.scene} ({g2.mode})",
                        baseline_release="pixel-exact + fence OK",
                        candidate_release=snap.release,
                        baseline_value="PASS",
                        candidate_value=", ".join(problems),
                        delta_pct=None,
                        message=f"Native Render G2 3D probe failure in {snap.release} ({g2.probe}/{g2.scene}): {', '.join(problems)}",
                    )
                )

        # Wave 6 Final: Tessellation safety regression gate (post-PR #128).
        if snap.tess_gate is not None:
            tg = snap.tess_gate
            tg_problems: list[str] = []
            if tg.status.upper() == "FAIL":
                tg_problems.append("status=FAIL")
            if tg.spirv_val_passed is False:
                tg_problems.append("spirv-val=FAIL")
            if (
                tg.offline_synth_checks_total is not None
                and tg.offline_synth_checks_passed is not None
                and tg.offline_synth_checks_passed < tg.offline_synth_checks_total
            ):
                tg_problems.append(
                    f"synth={tg.offline_synth_checks_passed}/{tg.offline_synth_checks_total}"
                )
            if (
                tg.offline_wiring_tests_total is not None
                and tg.offline_wiring_tests_passed is not None
                and tg.offline_wiring_tests_passed < tg.offline_wiring_tests_total
            ):
                tg_problems.append(
                    f"wiring={tg.offline_wiring_tests_passed}/{tg.offline_wiring_tests_total}"
                )
            if tg.hang_kills_delta is not None and tg.hang_kills_delta != 0:
                tg_problems.append(f"hang_kills_delta={tg.hang_kills_delta:+d}")
            if tg.fault_deltas_clean is False:
                tg_problems.append("fault_deltas_clean=false")
            if tg_problems:
                regressions.append(
                    RegressionFinding(
                        severity="FAIL",
                        category="tessellation_safety",
                        metric="Tessellation Safety Gate (PR #128)",
                        baseline_release="offline synth/wiring PASS + hang_kills_delta=0",
                        candidate_release=snap.release,
                        baseline_value="PASS",
                        candidate_value=", ".join(tg_problems),
                        delta_pct=None,
                        message=f"Tessellation safety gate failed in {snap.release}: {', '.join(tg_problems)}",
                    )
                )

        # Wave 6: VCN media status/integrity & GPUVM BO drain.
        # SKIPPED/PLANNED rows carry bit_exact=None and are informational; only
        # executed failures (FAIL/ABORTED or an explicit bit-exact mismatch) gate.
        for m in snap.media:
            if m.status.upper() in ("FAIL", "ABORTED") or m.bit_exact is False:
                regressions.append(
                    RegressionFinding(
                        severity="FAIL",
                        category="media_integrity",
                        metric=f"{m.workload} ({m.codec} {m.resolution})",
                        baseline_release="PASS",
                        candidate_release=snap.release,
                        baseline_value="PASS",
                        candidate_value=m.status,
                        delta_pct=None,
                        message=f"VCN media status failure in {snap.release}: {m.workload} ({m.codec} {m.resolution})",
                    )
                )
            if (m.vcn_errors_delta is not None and m.vcn_errors_delta != 0) or (
                m.vcn_resets_delta is not None and m.vcn_resets_delta != 0
            ):
                regressions.append(
                    RegressionFinding(
                        severity="FAIL",
                        category="vcn_fault",
                        metric=f"{m.workload} vcn errors/resets",
                        baseline_release="0/0",
                        candidate_release=snap.release,
                        baseline_value="errors=0, resets=0",
                        candidate_value=f"errors={m.vcn_errors_delta}, resets={m.vcn_resets_delta}",
                        delta_pct=None,
                        message=(
                            f"VCN fault during {m.workload} in {snap.release}: "
                            f"errors_delta={m.vcn_errors_delta}, resets_delta={m.vcn_resets_delta}"
                        ),
                    )
                )
            if m.bo_drain is not None and m.bo_drain != 0:
                regressions.append(
                    RegressionFinding(
                        severity="FAIL",
                        category="vcn_bo_drain",
                        metric=f"{m.workload} BO drain",
                        baseline_release="0",
                        candidate_release=snap.release,
                        baseline_value="0",
                        candidate_value=str(m.bo_drain),
                        delta_pct=None,
                        message=f"VCN GPUVM BO drain leak in {snap.release} ({m.workload}): bo_drain={m.bo_drain} (must be 0)",
                    )
                )

    # 4b. Release-over-release metric comparison (first snapshot = baseline, subsequent = candidates).
    if len(snaps) >= 2 and fail_on_regression_pct is not None:
        base = snaps[0]
        base_backends: dict[tuple[str, str], BackendBenchEntry] = {
            (e.workload, normalize_backend(e.backend)): e for e in base.backends
        }
        base_media: dict[str, MediaBenchEntry] = {m.workload: m for m in base.media}
        thr = float(fail_on_regression_pct)

        for cand in snaps[1:]:
            # Backend latency regressions (higher ms or us/CB is worse).
            for entry in cand.backends:
                key = (entry.workload, normalize_backend(entry.backend))
                ref = base_backends.get(key)
                if ref is None:
                    continue
                if ref.latency_ms is not None and entry.latency_ms is not None and ref.latency_ms > 0:
                    pct = _metric_delta_pct(ref.latency_ms, entry.latency_ms)
                    if pct > thr:
                        regressions.append(
                            RegressionFinding(
                                severity="FAIL",
                                category="backend_latency",
                                metric=f"{entry.workload} [{backend_display_name(entry.backend)}] latency_ms",
                                baseline_release=base.release,
                                candidate_release=cand.release,
                                baseline_value=f"{ref.latency_ms:.3f} ms",
                                candidate_value=f"{entry.latency_ms:.3f} ms",
                                delta_pct=pct,
                                message=(
                                    f"Latency regressed +{pct:.2f}% (>{thr:.2f}%) on "
                                    f"{entry.workload} ({entry.backend}): {ref.latency_ms:.3f} -> {entry.latency_ms:.3f} ms"
                                ),
                            )
                        )
                elif ref.us_per_cb is not None and entry.us_per_cb is not None and ref.us_per_cb > 0:
                    pct = _metric_delta_pct(ref.us_per_cb, entry.us_per_cb)
                    if pct > thr:
                        regressions.append(
                            RegressionFinding(
                                severity="FAIL",
                                category="backend_latency",
                                metric=f"{entry.workload} [{backend_display_name(entry.backend)}] us_per_cb",
                                baseline_release=base.release,
                                candidate_release=cand.release,
                                baseline_value=f"{ref.us_per_cb:.1f} us/CB",
                                candidate_value=f"{entry.us_per_cb:.1f} us/CB",
                                delta_pct=pct,
                                message=(
                                    f"Per-CB latency regressed +{pct:.2f}% (>{thr:.2f}%) on "
                                    f"{entry.workload} ({entry.backend}): {ref.us_per_cb:.1f} -> {entry.us_per_cb:.1f} us/CB"
                                ),
                            )
                        )

            # Media decode FPS regressions (lower FPS is worse).
            for m in cand.media:
                ref_m = base_media.get(m.workload)
                if ref_m is None:
                    continue
                if ref_m.decode_fps is not None and m.decode_fps is not None and ref_m.decode_fps > 0:
                    drop_pct = round(((ref_m.decode_fps - m.decode_fps) / ref_m.decode_fps) * 100.0, 2)
                    if drop_pct > thr:
                        regressions.append(
                            RegressionFinding(
                                severity="FAIL",
                                category="media_fps",
                                metric=f"{m.workload} ({m.codec} {m.resolution}) decode_fps",
                                baseline_release=base.release,
                                candidate_release=cand.release,
                                baseline_value=f"{ref_m.decode_fps:.1f} fps",
                                candidate_value=f"{m.decode_fps:.1f} fps",
                                delta_pct=-drop_pct,
                                message=(
                                    f"VCN decode FPS dropped -{drop_pct:.2f}% (>{thr:.2f}%) on "
                                    f"{m.workload}: {ref_m.decode_fps:.1f} -> {m.decode_fps:.1f} fps"
                                ),
                            )
                        )

            # Desktop P99 frame time regression (higher ms is worse).
            if (
                base.desktop.p99_frame_ms is not None
                and cand.desktop.p99_frame_ms is not None
                and base.desktop.p99_frame_ms > 0
            ):
                pct = _metric_delta_pct(base.desktop.p99_frame_ms, cand.desktop.p99_frame_ms)
                if pct > thr:
                    regressions.append(
                        RegressionFinding(
                            severity="FAIL",
                            category="desktop_p99",
                            metric="WindowServer P99 frame time",
                            baseline_release=base.release,
                            candidate_release=cand.release,
                            baseline_value=f"{base.desktop.p99_frame_ms:.2f} ms",
                            candidate_value=f"{cand.desktop.p99_frame_ms:.2f} ms",
                            delta_pct=pct,
                            message=(
                                f"WindowServer P99 frame time regressed +{pct:.2f}% (>{thr:.2f}%): "
                                f"{base.desktop.p99_frame_ms:.2f} -> {cand.desktop.p99_frame_ms:.2f} ms"
                            ),
                        )
                    )

            # Native Render G1 median GPU latency regression.
            base_g1 = {s.scene: s for s in summarize_g1_runs(base.g1_scenes)}
            for s in summarize_g1_runs(cand.g1_scenes):
                ref_s = base_g1.get(s.scene)
                if ref_s is None or ref_s.gpu_ms_median is None or s.gpu_ms_median is None or ref_s.gpu_ms_median <= 0:
                    continue
                pct = _metric_delta_pct(ref_s.gpu_ms_median, s.gpu_ms_median)
                if pct > thr:
                    regressions.append(
                        RegressionFinding(
                            severity="FAIL",
                            category="render_g1_latency",
                            metric=f"G1 {s.scene} gpu_ms median",
                            baseline_release=base.release,
                            candidate_release=cand.release,
                            baseline_value=f"{ref_s.gpu_ms_median:.3f} ms",
                            candidate_value=f"{s.gpu_ms_median:.3f} ms",
                            delta_pct=pct,
                            message=(
                                f"Native Render G1 {s.scene} GPU latency regressed +{pct:.2f}% (>{thr:.2f}%): "
                                f"{ref_s.gpu_ms_median:.3f} -> {s.gpu_ms_median:.3f} ms"
                            ),
                        )
                    )

            # P3B native blit latency regression.
            if (
                cand.blit_suite is not None
                and base.blit_suite is not None
                and base.blit_suite.native_latency_ms is not None
                and cand.blit_suite.native_latency_ms is not None
                and base.blit_suite.native_latency_ms > 0
            ):
                pct = _metric_delta_pct(base.blit_suite.native_latency_ms, cand.blit_suite.native_latency_ms)
                if pct > thr:
                    regressions.append(
                        RegressionFinding(
                            severity="FAIL",
                            category="blit_latency",
                            metric="P3B native blit latency_ms",
                            baseline_release=base.release,
                            candidate_release=cand.release,
                            baseline_value=f"{base.blit_suite.native_latency_ms:.3f} ms",
                            candidate_value=f"{cand.blit_suite.native_latency_ms:.3f} ms",
                            delta_pct=pct,
                            message=(
                                f"P3B native blit latency regressed +{pct:.2f}% (>{thr:.2f}%): "
                                f"{base.blit_suite.native_latency_ms:.3f} -> {cand.blit_suite.native_latency_ms:.3f} ms"
                            ),
                        )
                    )

            # AIR->NIR native compute latency regression.
            if (
                cand.air_nir is not None
                and base.air_nir is not None
                and base.air_nir.best_native_ms is not None
                and cand.air_nir.best_native_ms is not None
                and base.air_nir.best_native_ms > 0
            ):
                pct = _metric_delta_pct(base.air_nir.best_native_ms, cand.air_nir.best_native_ms)
                if pct > thr:
                    regressions.append(
                        RegressionFinding(
                            severity="FAIL",
                            category="air_nir_latency",
                            metric="AIR->NIR native compute latency_ms",
                            baseline_release=base.release,
                            candidate_release=cand.release,
                            baseline_value=f"{base.air_nir.best_native_ms:.3f} ms",
                            candidate_value=f"{cand.air_nir.best_native_ms:.3f} ms",
                            delta_pct=pct,
                            message=(
                                f"AIR->NIR native compute latency regressed +{pct:.2f}% (>{thr:.2f}%): "
                                f"{base.air_nir.best_native_ms:.3f} -> {cand.air_nir.best_native_ms:.3f} ms"
                            ),
                        )
                    )

    release_notes_rows = _build_release_notes_rows(
        snaps, backend_rows, media_rows, g1_rows, blit_rows, air_nir_rows
    )
    passed = not any(r.severity == "FAIL" for r in regressions)
    ts = generated_utc or _dt.datetime.now(tz=_dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    return DashboardReport(
        schema=DASHBOARD_REPORT_SCHEMA,
        generated_utc=ts,
        releases=releases,
        snapshots=snaps,
        backend_rows=tuple(backend_rows),
        media_rows=tuple(media_rows),
        desktop_rows=tuple(desktop_rows),
        regression_threshold_pct=fail_on_regression_pct,
        regressions=tuple(regressions),
        has_any_fault_drift=has_any_fault_drift,
        passed=passed,
        g1_rows=tuple(g1_rows),
        g1_run_rows=tuple(g1_run_rows),
        g1_metal_rows=tuple(g1_metal_rows),
        g2_rows=tuple(g2_rows),
        tess_gate_rows=tuple(tess_gate_rows),
        blit_rows=tuple(blit_rows),
        air_nir_rows=tuple(air_nir_rows),
        sensor_rows=tuple(sensor_rows),
        release_notes_rows=tuple(release_notes_rows),
    )


# --------------------------------------------------------------------------- #
# Markdown Renderer (GFM tables + ASCII bar + Mermaid summary)
# --------------------------------------------------------------------------- #

def _fmt_num(val: float | None, suffix: str = "", digits: int = 3) -> str:
    if val is None:
        return "-"
    return f"{val:.{digits}f}{suffix}"


def _fmt_bool(val: bool | None, *, true_str: str = "PASS", false_str: str = "FAIL") -> str:
    if val is None:
        return "-"
    return true_str if val else false_str


def _ascii_bar(ratio: float, max_ratio: float, width: int = 24) -> str:
    if max_ratio <= 0 or ratio <= 0:
        return ""
    filled = max(1, min(width, int(round((ratio / max_ratio) * width))))
    return "#" * filled


def render_markdown(report: DashboardReport) -> str:
    lines: list[str] = [
        "# NullArc Performance & Stability Benchmark Dashboard",
        "",
        f"- **Schema:** `{report.schema}`",
        f"- **Generated (UTC):** `{report.generated_utc}`",
        f"- **Releases Compared:** {', '.join(f'`{r}`' for r in report.releases)}",
        f"- **Overall Verdict:** **{'PASS' if report.passed else 'FAIL'}**",
        f"- **7-Sysctl Fault Drift:** **{'FAULT DRIFT DETECTED' if report.has_any_fault_drift else '0 (CLEAN)'}**",
    ]
    if report.regression_threshold_pct is not None:
        lines.append(f"- **Regression Threshold:** `{report.regression_threshold_pct:.1f}%`")

    # Release metadata summary.
    lines.extend(
        [
            "",
            "## 1. Release Snapshot Inventory",
            "",
            "| Release | Source Format | Hardware | macOS | kext Build | Wave32 Interlock | Timestamp (UTC) |",
            "|---|---|---|---|---:|---|---|",
        ]
    )
    for s in report.snapshots:
        kb = str(s.kext_build) if s.kext_build is not None else "-"
        w32 = _fmt_bool(s.wave32_interlock, true_str="YES", false_str="NO")
        lines.append(
            f"| `{s.release}` | `{s.source_format}` | {s.hardware or '-'} | "
            f"`{s.macos_version or '-'}` | `{kb}` | `{w32}` | `{s.timestamp_utc or '-'}` |"
        )

    # Section 2: Publication-ready release notes comparison table.
    lines.extend(["", "## 2. Release Notes Comparison (RADV vs Native)", ""])
    if report.release_notes_rows:
        lines.extend(
            [
                "| Release | Subsystem | Workload | RADV / Baseline | Native | Speedup / Delta | Parity | Status |",
                "|---|---|---|---|---|---|---|---|",
            ]
        )
        for r in report.release_notes_rows:
            lines.append(
                f"| `{r.get('release', '-')}` | **{r.get('subsystem', '-')}** | `{r.get('workload', '-')}` | "
                f"{r.get('radv_baseline', '-')} | {r.get('native', '-')} | {r.get('speedup_or_delta', '-')} | "
                f"{r.get('parity', '-')} | **{r.get('status', 'PASS')}** |"
            )
    else:
        lines.append("_No RADV-vs-Native comparison rows available._")

    # Section 3: Backend comparisons.
    lines.extend(["", "## 3. Compute / Blit / Render Backend Comparison", ""])
    if report.backend_rows:
        lines.extend(
            [
                "| Release | Category | Workload | Backend | Latency (ms) | us/CB | Speedup vs RADV | Bit-Exact | Status |",
                "|---|---|---|---|---:|---:|---:|---|---|",
            ]
        )
        for r in report.backend_rows:
            sp = f"**{r.speedup_vs_radv:.2f}x**" if r.speedup_vs_radv is not None else "-"
            ex = _fmt_bool(r.bit_exact, true_str="Exact", false_str="MISMATCH")
            lines.append(
                f"| `{r.release}` | `{r.category}` | `{r.workload}` | {r.backend_label} | "
                f"{_fmt_num(r.latency_ms, digits=3)} | {_fmt_num(r.us_per_cb, digits=1)} | "
                f"{sp} | {ex} | **{r.status}** |"
            )

        # ASCII speedup chart for rows with computed speedup.
        speedup_rows = [r for r in report.backend_rows if r.speedup_vs_radv is not None]
        if speedup_rows:
            max_sp = max(r.speedup_vs_radv for r in speedup_rows if r.speedup_vs_radv is not None)
            lines.extend(["", "### Speedup Summary (vs RADV Baseline)", "", "```text"])
            for r in speedup_rows:
                assert r.speedup_vs_radv is not None
                bar = _ascii_bar(r.speedup_vs_radv, max_sp, width=28)
                label = f"{r.release} | {r.workload} | {r.backend_label}"
                lines.append(f"{label:<56} {bar:<28} {r.speedup_vs_radv:>6.2f}x")
            lines.append("```")

        # Mermaid XY chart for the latest release's latency comparison (if >= 2 bars).
        latest_rel = report.releases[-1]
        latest_lat = [
            r for r in report.backend_rows if r.release == latest_rel and r.latency_ms is not None
        ]
        if len(latest_lat) >= 2:
            chart_items = latest_lat[:10]
            x_labels = ", ".join(
                f'"{r.workload}:{r.backend}"' for r in chart_items
            )
            y_vals = ", ".join(f"{r.latency_ms:.3f}" for r in chart_items if r.latency_ms is not None)
            max_y = max(r.latency_ms for r in chart_items if r.latency_ms is not None)
            y_top = round(max_y * 1.15, 3) if max_y > 0 else 1.0
            lines.extend(
                [
                    "",
                    f"### Latency Comparison (`{latest_rel}`)",
                    "",
                    "```mermaid",
                    "xychart-beta",
                    f'    title "Backend Latency (ms, lower is better) - {latest_rel}"',
                    f"    x-axis [{x_labels}]",
                    f'    y-axis "Latency (ms)" 0 --> {y_top}',
                    f"    bar [{y_vals}]",
                    "```",
                ]
            )
    else:
        lines.append("_No backend benchmark rows in provided snapshots._")

    # Section 4: Native Render G1 Multi-Layer Compositor.
    lines.extend(["", "## 4. Native Render G1 Multi-Layer Compositor (4 Scenes, 3-Run Repeatability)", ""])
    if report.g1_rows:
        lines.extend(
            [
                "| Release | Scene | Tier | Runs | Median GPU (ms) | Min / Max (ms) | Spread | Exact / Within-Tol / Pixels | Max Delta | Pad Bytes (Corruptions) | Fence | Repeatable | Status |",
                "|---|---|---|---:|---:|---|---:|---|---:|---|---|---|---|",
            ]
        )
        for g in report.g1_rows:
            pix = (
                f"{g.get('exact_pixels') if g.get('exact_pixels') is not None else '-'} / "
                f"{g.get('within_tol_pixels') if g.get('within_tol_pixels') is not None else '-'} / "
                f"{g.get('total_pixels') if g.get('total_pixels') is not None else '-'}"
            )
            minmax = (
                f"{_fmt_num(g.get('gpu_ms_min'), digits=3)} / {_fmt_num(g.get('gpu_ms_max'), digits=3)}"
                if g.get("gpu_ms_min") is not None
                else "-"
            )
            pad = (
                f"{g.get('pad_bytes') if g.get('pad_bytes') is not None else '-'}B "
                f"(corrupt={g.get('pad_corruptions') if g.get('pad_corruptions') is not None else '-'})"
            )
            fence_txt = _fmt_bool(g.get("fence_ok"), true_str="OK", false_str="MISMATCH")
            rep_txt = _fmt_bool(g.get("repeatable"), true_str="YES", false_str="NO")
            lines.append(
                f"| `{g.get('release', '-')}` | `{g.get('scene', '-')}` | {g.get('tier') or '-'} | "
                f"{g.get('runs', 0)} | {_fmt_num(g.get('gpu_ms_median'), digits=3)} | {minmax} | "
                f"{_fmt_num(g.get('gpu_ms_spread_pct'), '%', 2)} | {pix} | "
                f"{g.get('max_delta') if g.get('max_delta') is not None else '-'} | {pad} | "
                f"{fence_txt} | {rep_txt} | **{g.get('status', 'PASS')}** |"
            )
        if report.g1_run_rows:
            lines.extend(
                [
                    "",
                    "### G1 Raw Runs",
                    "",
                    "| Release | Scene | Run | Status | GPU (ms) | Exact | Within Tol | Total Pixels | Max Delta | Pad Corruptions | Fence |",
                    "|---|---|---:|---|---:|---:|---:|---:|---:|---:|---|",
                ]
            )
            for r in report.g1_run_rows:
                lines.append(
                    f"| `{r.get('release', '-')}` | `{r.get('scene', '-')}` | {r.get('run', '-')} | "
                    f"**{r.get('status', 'PASS')}** | {_fmt_num(r.get('gpu_ms'), digits=3)} | "
                    f"{r.get('exact_pixels') if r.get('exact_pixels') is not None else '-'} | "
                    f"{r.get('within_tol_pixels') if r.get('within_tol_pixels') is not None else '-'} | "
                    f"{r.get('total_pixels') if r.get('total_pixels') is not None else '-'} | "
                    f"{r.get('max_delta') if r.get('max_delta') is not None else '-'} | "
                    f"{r.get('pad_corruptions') if r.get('pad_corruptions') is not None else '-'} | "
                    f"{_fmt_bool(r.get('fence_ok'), true_str='OK', false_str='MISMATCH')} |"
                )
    else:
        lines.append("_No Native Render G1 scene rows in provided snapshots._")

    # Section 4b: Wave 6 Final Native Render G1 Metal Opt-In, G2 3D & Tessellation Safety Gate.
    if report.g1_metal_rows:
        lines.extend(["", "### Native Render G1 Metal Opt-In API Probe (`metal_native_render_g1_probe`, PR #127)", ""])
        lines.extend(
            [
                "| Release | Scene | Mode | Pixels (Exact / Total) | Elapsed (ms) | GPU Calls | Status |",
                "|---|---|---|---:|---:|---:|---|",
            ]
        )
        for gm in report.g1_metal_rows:
            px = (
                f"{gm.get('exact_pixels') if gm.get('exact_pixels') is not None else '-'} / "
                f"{gm.get('pixels') if gm.get('pixels') is not None else '-'}"
            )
            lines.append(
                f"| `{gm.get('release', '-')}` | `{gm.get('scene', '-')}` | `{gm.get('mode', '-')}` | "
                f"{px} | {_fmt_num(gm.get('elapsed_ms'), digits=3)} | "
                f"{gm.get('gpu_calls') if gm.get('gpu_calls') is not None else '-'} | "
                f"**{gm.get('status', 'PASS')}** |"
            )

    if report.g2_rows:
        lines.extend(["", "### Native Render G2 3D Probes (`native_render_g2_probe` & `metal_native_render_g2_probe`, PR #124 / #129)", ""])
        lines.extend(
            [
                "| Release | Probe | Scene | Mode | RTs | GPU (ms) | Exact / Pixels | Fence | Depth Write | Fail-Closed | Status |",
                "|---|---|---|---|---:|---:|---:|---|---|---|---|",
            ]
        )
        for g2 in report.g2_rows:
            px = (
                f"{g2.get('exact_pixels') if g2.get('exact_pixels') is not None else '-'} / "
                f"{g2.get('total_pixels') if g2.get('total_pixels') is not None else '-'}"
            )
            lines.append(
                f"| `{g2.get('release', '-')}` | `{g2.get('probe', '-')}` | `{g2.get('scene', '-')}` | "
                f"`{g2.get('mode', '-')}` | {g2.get('rt_count') if g2.get('rt_count') is not None else '-'} | "
                f"{_fmt_num(g2.get('gpu_ms'), digits=3)} | {px} | "
                f"{_fmt_bool(g2.get('fence_ok'), true_str='OK', false_str='MISMATCH')} | "
                f"{_fmt_bool(g2.get('depth_write_ok'), true_str='OK', false_str='MISSING')} | "
                f"{_fmt_bool(g2.get('fail_closed_ok'), true_str='PASS', false_str='FAIL')} | "
                f"**{g2.get('status', 'PASS')}** |"
            )

    if report.tess_gate_rows:
        lines.extend(["", "### Tessellation Safety Regression Gate (Post-PR #128)", ""])
        lines.extend(
            [
                "| Release | Offline Synth | Offline Wiring | `spirv-val` | Staged / Trust / Rollback | Live Executed | `hang_kills` Delta | Offline Ready | Controlled Live Ready | Status |",
                "|---|---|---|---|---|---|---:|---|---|---|",
            ]
        )
        for tg in report.tess_gate_rows:
            synth = (
                f"{tg.get('offline_synth_checks_passed')}/{tg.get('offline_synth_checks_total')}"
                if tg.get("offline_synth_checks_total") is not None
                else "-"
            )
            wiring = (
                f"{tg.get('offline_wiring_tests_passed')}/{tg.get('offline_wiring_tests_total')}"
                if tg.get("offline_wiring_tests_total") is not None
                else "-"
            )
            readiness = (
                f"{_fmt_bool(tg.get('staged_bundle_verified'), true_str='YES', false_str='NO')} / "
                f"{_fmt_bool(tg.get('trust_list_verified'), true_str='YES', false_str='NO')} / "
                f"{_fmt_bool(tg.get('rollback_verified'), true_str='YES', false_str='NO')}"
            )
            hk = tg.get("hang_kills_delta")
            hk_txt = f"{hk:+d}" if isinstance(hk, int) and hk != 0 else ("0" if hk == 0 else "-")
            lines.append(
                f"| `{tg.get('release', '-')}` | `{synth}` | `{wiring}` | "
                f"{_fmt_bool(tg.get('spirv_val_passed'), true_str='PASS', false_str='FAIL')} | "
                f"{readiness} | {_fmt_bool(tg.get('live_executed'), true_str='YES', false_str='NO')} | "
                f"{hk_txt} | {_fmt_bool(tg.get('offline_ready'), true_str='YES', false_str='NO')} | "
                f"{_fmt_bool(tg.get('controlled_live_ready'), true_str='YES', false_str='NO')} | "
                f"**{tg.get('status', 'PASS')}** |"
            )

    # Section 5: Stage 3 AIR->NIR compute & opt-in 2D texture.
    lines.extend(["", "## 5. Stage 3 AIR->NIR Compute & 2D Texture Opt-In (`NVMTL_AIR_COMPILER_TEX=1`)", ""])
    if report.air_nir_rows:
        lines.extend(
            [
                "| Release | RADV (ms) | Native (ms) | Air->NIR (ms) | Speedup vs RADV | AIR->NIR Hit Rate | Compile Failures | Self-Contained PB Coverage | 2D Tex Coverage | Crashes | Status |",
                "|---|---:|---:|---:|---:|---:|---:|---|---:|---:|---|",
            ]
        )
        for a in report.air_nir_rows:
            pb = a.get("pure_buffer_self_contained_pct")
            pb_txt = (
                f"{a.get('pure_buffer_covered')}/{a.get('pure_buffer_total')} ({pb:.1f}%)"
                if pb is not None
                else "-"
            )
            tx = a.get("tex_coverage_pct")
            tx_txt = (
                f"{a.get('tex_covered')}/{a.get('tex_total')} ({tx:.1f}%)"
                + (f" [opt-in={'ON' if a.get('tex_opt_in_enabled') else 'OFF'}]" if a.get("tex_opt_in_enabled") is not None else "")
                if tx is not None
                else "-"
            )
            sp = a.get("native_speedup_vs_radv")
            lines.append(
                f"| `{a.get('release', '-')}` | {_fmt_num(a.get('radv_compute_ms'), digits=3)} | "
                f"{_fmt_num(a.get('native_compute_ms'), digits=3)} | {_fmt_num(a.get('native_air_nir_ms'), digits=3)} | "
                f"{f'{sp:.2f}x' if sp is not None else '-'} | {_fmt_num(a.get('hit_rate_pct'), '%', 1)} | "
                f"{a.get('compile_failures') if a.get('compile_failures') is not None else '-'} | "
                f"{pb_txt} | {tx_txt} | {a.get('crashes') if a.get('crashes') is not None else '-'} | "
                f"**{a.get('status', 'PASS')}** |"
            )
        tex_rows = []
        for a in report.air_nir_rows:
            for k in a.get("tex_probe") or ():
                tex_rows.append((a.get("release", "-"), k))
        if tex_rows:
            lines.extend(
                [
                    "",
                    "### `metal_air_tex_probe` 2D Texture Comparison (Optional)",
                    "",
                    "| Release | Kernel | RADV (ms) | Native (ms) | Speedup | Bit-Exact | Status |",
                    "|---|---|---:|---:|---:|---|---|",
                ]
            )
            for rel, k in tex_rows:
                sp = k.get("speedup_vs_radv")
                lines.append(
                    f"| `{rel}` | `{k.get('kernel', '-')}` | {_fmt_num(k.get('radv_ms'), digits=3)} | "
                    f"{_fmt_num(k.get('native_ms'), digits=3)} | {f'{sp:.2f}x' if sp is not None else '-'} | "
                    f"{_fmt_bool(k.get('bit_exact'), true_str='Exact', false_str='MISMATCH')} | "
                    f"**{k.get('status', 'PASS')}** |"
                )
    else:
        lines.append("_No Stage 3 AIR->NIR / 2D texture rows in provided snapshots._")

    # Section 6: P3B Native Blit & Cross-Queue Coherence.
    lines.extend(["", "## 6. P3B Native Blit & Cross-Queue Coherence (7/7 Suite)", ""])
    if report.blit_rows:
        lines.extend(
            [
                "| Release | Tests Passed | `blit_compute_blit` | `fallback_unaligned_fill` | RADV (ms) | Native (ms) | Speedup vs RADV | Throughput (MiB/s) | Status |",
                "|---|---:|---|---|---:|---:|---:|---:|---|",
            ]
        )
        for b in report.blit_rows:
            sp = b.get("native_speedup_vs_radv")
            lines.append(
                f"| `{b.get('release', '-')}` | **{b.get('tests_passed', 0)}/{b.get('tests_total', 7)}** | "
                f"{_fmt_bool(b.get('blit_compute_blit'), true_str='PASS', false_str='FAIL')} | "
                f"{_fmt_bool(b.get('fallback_unaligned_fill'), true_str='PASS', false_str='FAIL')} | "
                f"{_fmt_num(b.get('radv_latency_ms'), digits=3)} | {_fmt_num(b.get('native_latency_ms'), digits=3)} | "
                f"{f'{sp:.2f}x' if sp is not None else '-'} | {_fmt_num(b.get('throughput_mib_s'), digits=1)} | "
                f"**{b.get('status', 'PASS')}** |"
            )
        case_names: list[str] = []
        for b in report.blit_rows:
            for c in b.get("cases") or ():
                if c.get("name") and c["name"] not in case_names:
                    case_names.append(c["name"])
        if case_names:
            lines.extend(
                [
                    "",
                    "| Release | " + " | ".join(f"`{n}`" for n in case_names) + " |",
                    "|---|" + "|".join(["---"] * len(case_names)) + "|",
                ]
            )
            for b in report.blit_rows:
                cmap = {c.get("name"): c.get("passed") for c in b.get("cases") or ()}
                cells = [_fmt_bool(cmap.get(n), true_str="PASS", false_str="FAIL") for n in case_names]
                lines.append(f"| `{b.get('release', '-')}` | " + " | ".join(cells) + " |")
    else:
        lines.append("_No P3B native blit suite rows in provided snapshots._")

    # Section 7: Media & Power (VCN 4.0.2).
    lines.extend(["", "## 7. Media & Power (VCN 4.0.2 — 4K GPUVM & 1080p AV1)", ""])
    if report.media_rows:
        lines.extend(
            [
                "| Release | Workload | Codec | Res | Decode FPS | Decode (ms) | CPU% (HW / SW) | CPU Reduction | STAPM (W) | GFX / SoC / CPU (C) | Pix Fmt / Refs | GPUVM | Dec / Err / Rst Δ | BO Drain | Status |",
                "|---|---|---|---|---:|---:|---|---:|---:|---|---|---|---:|---:|---|",
            ]
        )
        for m in report.media_rows:
            cpu_hw = _fmt_num(m.get("cpu_pct_hw"), "%", 1)
            cpu_sw = _fmt_num(m.get("cpu_pct_sw"), "%", 1)
            cpu_pair = f"{cpu_hw} / {cpu_sw}" if (m.get("cpu_pct_hw") is not None or m.get("cpu_pct_sw") is not None) else "-"
            red = _fmt_num(m.get("computed_cpu_reduction_pct"), "%", 1)
            temps = " / ".join(
                _fmt_num(m.get(k), "", 1) for k in ("gfx_temp_c", "soc_temp_c", "cpu_temp_c")
            )
            fmt_refs = m.get("pixel_format") or "-"
            if m.get("refs") is not None:
                fmt_refs += f" / refs={m.get('refs')}"
            gpuvm_txt = _fmt_bool(m.get("gpuvm_enabled"), true_str="ON", false_str="OFF")
            ctr = (
                f"{m.get('vcn_decodes_delta') if m.get('vcn_decodes_delta') is not None else '-'} / "
                f"{m.get('vcn_errors_delta') if m.get('vcn_errors_delta') is not None else '-'} / "
                f"{m.get('vcn_resets_delta') if m.get('vcn_resets_delta') is not None else '-'}"
            )
            drain = m.get("bo_drain")
            lines.append(
                f"| `{m['release']}` | `{m['workload']}` | {m['codec']} | {m['resolution']} | "
                f"{_fmt_num(m.get('decode_fps'), digits=1)} | {_fmt_num(m.get('computed_decode_ms'), digits=3)} | "
                f"{cpu_pair} | {red} | "
                f"{_fmt_num(m.get('stapm_watts'), digits=1)} | {temps} | {fmt_refs} | {gpuvm_txt} | "
                f"{ctr} | {drain if drain is not None else '-'} | **{m.get('status', 'PASS')}** |"
            )
    else:
        lines.append("_No VCN media benchmark rows in provided snapshots._")

    # Section 8: Desktop Smoothness & 7 Fault Sysctl Gate.
    lines.extend(["", "## 8. Desktop Smoothness (120 Hz WindowServer) & 7-Sysctl Fault Gate", ""])
    lines.extend(
        [
            "| Release | Refresh (Hz) | P50 (ms) | P95 (ms) | P99 (ms) | ZC Hit Rate | WS PID Stable | Fault Drift (7 sysctls) |",
            "|---|---:|---:|---:|---:|---:|---|---|",
        ]
    )
    for d in report.desktop_rows:
        ws_ok = _fmt_bool(d.get("windowserver_pid_stable"), true_str="Stable", false_str="CHANGED (FAIL)")
        drift_keys = d.get("fault_drift_keys") or []
        if drift_keys:
            fd = d.get("fault_deltas") or {}
            drift_str = "**RED ALERT: " + ", ".join(f"{k}={fd.get(k):+d}" for k in drift_keys) + "**"
        elif d.get("windowserver_pid_stable") is False:
            drift_str = "**RED ALERT: WindowServer PID changed**"
        else:
            fd = d.get("fault_deltas") or {}
            known = sum(1 for k in FAULT_SYSCTLS if fd.get(k) is not None)
            drift_str = f"0 / {known} clean" if known else "n/a"
        lines.append(
            f"| `{d['release']}` | {_fmt_num(d.get('refresh_hz'), digits=1)} | "
            f"{_fmt_num(d.get('p50_frame_ms'), digits=2)} | {_fmt_num(d.get('p95_frame_ms'), digits=2)} | "
            f"{_fmt_num(d.get('p99_frame_ms'), digits=2)} | {_fmt_num(d.get('zc_hit_rate_pct'), '%', 2)} | "
            f"{ws_ok} | {drift_str} |"
        )

    # Detailed 7-fault matrix per release.
    lines.extend(["", "### 7-Fault Sysctl Breakdown", ""])
    header = "| Release | " + " | ".join(f"`{k.replace('debug.', '')}`" for k in FAULT_SYSCTLS) + " |"
    sep = "|---|" + "|".join(["---:"] * len(FAULT_SYSCTLS)) + "|"
    lines.extend([header, sep])
    for d in report.desktop_rows:
        fd = d.get("fault_deltas") or {}
        cells = []
        for k in FAULT_SYSCTLS:
            v = fd.get(k)
            if v is None:
                cells.append("-")
            elif v != 0:
                cells.append(f"**{v:+d} (FAIL)**")
            else:
                cells.append("0")
        lines.append(f"| `{d['release']}` | " + " | ".join(cells) + " |")

    # Section 9: GPU Sensor Telemetry.
    lines.extend(["", "## 9. GPU Sensor Telemetry (`SMCPhxSensor` TG0D/PCPG + `IOAccelerator` + `PhxBringup`)", ""])
    if report.sensor_rows:
        lines.extend(
            [
                "| Release | SMC TG0D (C) | SMC PCPG (W) | IOAccel Core / Mem (MHz) | IOAccel Temp (C) | IOAccel Power (W) | GFXCLK (MHz) | Busy (%) | APU (W) | GFX / SoC / CPU (C) |",
                "|---|---:|---:|---|---:|---:|---:|---:|---:|---|",
            ]
        )
        for s in report.sensor_rows:
            io_clk = (
                f"{_fmt_num(s.get('ioaccel_gpu_core_clock_mhz'), digits=1)} / "
                f"{_fmt_num(s.get('ioaccel_gpu_memory_clock_mhz'), digits=1)}"
            )
            temps = " / ".join(
                _fmt_num(s.get(k), "", 1) for k in ("gfx_temp_c", "soc_temp_c", "cpu_temp_c")
            )
            lines.append(
                f"| `{s.get('release', '-')}` | {_fmt_num(s.get('smc_tg0d_c'), digits=2)} | "
                f"{_fmt_num(s.get('smc_pcpg_w'), digits=2)} | {io_clk} | "
                f"{_fmt_num(s.get('ioaccel_temp_c'), digits=2)} | {_fmt_num(s.get('ioaccel_total_power_w'), digits=2)} | "
                f"{_fmt_num(s.get('gfxclk_mhz'), digits=1)} | {_fmt_num(s.get('gpu_busy_pct'), digits=1)} | "
                f"{_fmt_num(s.get('apu_watts'), digits=2)} | {temps} |"
            )
    else:
        lines.append("_No GPU sensor telemetry rows in provided snapshots._")

    # Section 10: Regression Gate Findings.
    lines.extend(["", "## 10. Regression & Stability Gate Verdict", ""])
    if report.regressions:
        lines.extend(
            [
                "| Severity | Category | Metric | Baseline -> Candidate | Delta | Details |",
                "|---|---|---|---|---:|---|",
            ]
        )
        for reg in report.regressions:
            dp = f"{reg.delta_pct:+.2f}%" if reg.delta_pct is not None else "-"
            lines.append(
                f"| **{reg.severity}** | `{reg.category}` | `{reg.metric}` | "
                f"`{reg.baseline_value}` -> `{reg.candidate_value}` | {dp} | {reg.message} |"
            )
    else:
        lines.append("All stability, fault-counter, bit-exactness, and regression gates **PASSED** (0 regressions, 0 fault drift).")

    lines.append("")
    return "\n".join(lines)


# --------------------------------------------------------------------------- #
# Offline Single-File HTML + Inline SVG Chart Renderer
# --------------------------------------------------------------------------- #

def _esc(val: Any) -> str:
    return _html.escape(str(val), quote=True)


def _svg_horizontal_bar_chart(
    title: str,
    subtitle: str,
    bars: Sequence[tuple[str, float, str, str]],
    *,
    unit: str = "",
    reference_value: float | None = None,
    reference_label: str = "",
) -> str:
    """Render a clean, self-contained inline SVG horizontal bar chart.

    Each bar tuple is ``(label, value, color_hex, value_text)``.
    """
    if not bars:
        return ""

    row_h = 34
    top_pad = 54
    bottom_pad = 28
    left_pad = 240
    right_pad = 100
    chart_w = 480
    total_w = left_pad + chart_w + right_pad
    total_h = top_pad + len(bars) * row_h + bottom_pad

    max_val = max(v for _, v, _, _ in bars)
    if reference_value is not None and reference_value > max_val:
        max_val = reference_value
    if max_val <= 0:
        max_val = 1.0

    parts: list[str] = [
        f'<svg viewBox="0 0 {total_w} {total_h}" width="100%" role="img" '
        f'aria-label="{_esc(title)}" class="svg-chart">',
        f'  <text x="16" y="24" class="svg-title">{_esc(title)}</text>',
        f'  <text x="16" y="42" class="svg-subtitle">{_esc(subtitle)}</text>',
    ]

    # Grid lines (0%, 25%, 50%, 75%, 100%).
    for frac in (0.0, 0.25, 0.5, 0.75, 1.0):
        gx = left_pad + frac * chart_w
        gval = frac * max_val
        parts.append(
            f'  <line x1="{gx:.1f}" y1="{top_pad - 6}" x2="{gx:.1f}" '
            f'y2="{total_h - bottom_pad}" class="svg-grid" />'
        )
        parts.append(
            f'  <text x="{gx:.1f}" y="{total_h - 8}" text-anchor="middle" '
            f'class="svg-axis">{gval:.2f}{_esc(unit)}</text>'
        )

    # Optional vertical reference threshold line (e.g., 8.33 ms 120Hz frame budget or 1.0x RADV).
    if reference_value is not None and reference_value > 0:
        rx = left_pad + (reference_value / max_val) * chart_w
        parts.append(
            f'  <line x1="{rx:.1f}" y1="{top_pad - 8}" x2="{rx:.1f}" '
            f'y2="{total_h - bottom_pad}" class="svg-ref-line" />'
        )
        if reference_label:
            parts.append(
                f'  <text x="{rx + 4:.1f}" y="{top_pad - 10}" class="svg-ref-label">'
                f'{_esc(reference_label)}</text>'
            )

    # Bars.
    for idx, (label, val, color, val_txt) in enumerate(bars):
        y = top_pad + idx * row_h
        bw = max(2.0, (val / max_val) * chart_w)
        short_label = label if len(label) <= 34 else (label[:31] + "...")
        parts.append(
            f'  <text x="{left_pad - 10}" y="{y + 18}" text-anchor="end" '
            f'class="svg-label">{_esc(short_label)}</text>'
        )
        parts.append(
            f'  <rect x="{left_pad}" y="{y + 4}" width="{bw:.1f}" height="20" '
            f'rx="4" fill="{_esc(color)}" />'
        )
        parts.append(
            f'  <text x="{left_pad + bw + 8:.1f}" y="{y + 18}" '
            f'class="svg-val">{_esc(val_txt)}</text>'
        )

    parts.append("</svg>")
    return "\n".join(parts)


def render_html(report: DashboardReport) -> str:
    """Render a self-contained single-file HTML dashboard with inline SVG charts."""
    # Build SVG Chart 1: Backend Speedup vs RADV.
    speedup_bars: list[tuple[str, float, str, str]] = []
    for r in report.backend_rows:
        if r.speedup_vs_radv is not None:
            color = BACKEND_COLORS.get(r.backend, "#3b82f6")
            lbl = f"{r.release} / {r.workload} ({r.backend})"
            speedup_bars.append((lbl, r.speedup_vs_radv, color, f"{r.speedup_vs_radv:.2f}x"))

    svg_speedup = _svg_horizontal_bar_chart(
        "Backend Speedup vs RADV Baseline (Higher is Better)",
        "Normalized ratio (RADV latency / backend latency) across workloads and releases",
        speedup_bars,
        unit="x",
        reference_value=1.0,
        reference_label="1.0x RADV",
    )

    # Build SVG Chart 2: Backend Latency (ms).
    lat_bars: list[tuple[str, float, str, str]] = []
    for r in report.backend_rows:
        if r.latency_ms is not None:
            color = BACKEND_COLORS.get(r.backend, "#3b82f6")
            lbl = f"{r.release} / {r.workload} ({r.backend})"
            lat_bars.append((lbl, r.latency_ms, color, f"{r.latency_ms:.3f} ms"))

    svg_latency = _svg_horizontal_bar_chart(
        "Backend Median Latency (ms, Lower is Better)",
        "Direct latency comparison across RADV, Native Compute (SPIR-V / AIR->NIR->ACO), Blit, and Render",
        lat_bars,
        unit=" ms",
    )

    # Build SVG Chart 3: VCN Media Decode FPS.
    media_bars: list[tuple[str, float, str, str]] = []
    for m in report.media_rows:
        fps = m.get("decode_fps")
        if fps is not None:
            lbl = f"{m['release']} / {m['codec']} {m['resolution']}"
            media_bars.append((lbl, float(fps), "#0ea5e9", f"{float(fps):.1f} fps"))

    svg_media = _svg_horizontal_bar_chart(
        "VCN 4.0.2 Hardware Video Decode Throughput (FPS, Higher is Better)",
        "1080p / 4K HEVC Main10 and AV1 decode rates",
        media_bars,
        unit=" fps",
        reference_value=60.0,
        reference_label="60 fps",
    )

    # Build SVG Chart 4: WindowServer 120Hz P50/P95/P99 Frame Times.
    ws_bars: list[tuple[str, float, str, str]] = []
    for d in report.desktop_rows:
        rel = d["release"]
        for label_p, key_p, color_p in (
            ("P50", "p50_frame_ms", "#10b981"),
            ("P95", "p95_frame_ms", "#f59e0b"),
            ("P99", "p99_frame_ms", "#ef4444"),
        ):
            val = d.get(key_p)
            if val is not None:
                ws_bars.append((f"{rel} {label_p}", float(val), color_p, f"{float(val):.2f} ms"))

    svg_desktop = _svg_horizontal_bar_chart(
        "120 Hz WindowServer Frame Time Percentiles (ms, Lower is Better)",
        "Frame pacing vs 8.33 ms 120 Hz VBL budget",
        ws_bars,
        unit=" ms",
        reference_value=8.33,
        reference_label="8.33 ms (120Hz)",
    )

    # Build SVG Chart 5: Native Render G1 compositor scene latency (median GPU ms).
    g1_bars: list[tuple[str, float, str, str]] = []
    for g in report.g1_rows:
        med = g.get("gpu_ms_median")
        if med is not None:
            lbl = f"{g.get('release', '-')} / {g.get('scene', '-')}"
            g1_bars.append((lbl, float(med), "#14b8a6", f"{float(med):.3f} ms"))

    svg_g1 = _svg_horizontal_bar_chart(
        "Native Render G1 Compositor Scene GPU Time (ms, Lower is Better)",
        "Median across 3 runs per scene (4-scene multi-layer compositor suite)",
        g1_bars,
        unit=" ms",
    )

    verdict_cls = "badge-pass" if report.passed else "badge-fail"
    verdict_txt = "PASS" if report.passed else "FAIL"
    fault_cls = "badge-fail" if report.has_any_fault_drift else "badge-pass"
    fault_txt = "FAULT DRIFT DETECTED" if report.has_any_fault_drift else "0 FAULT DRIFT (CLEAN)"

    # Tables HTML.
    backend_tr: list[str] = []
    for r in report.backend_rows:
        ex_cls = "badge-pass" if r.bit_exact is True else ("badge-fail" if r.bit_exact is False else "badge-muted")
        ex_txt = _fmt_bool(r.bit_exact, true_str="Exact", false_str="MISMATCH")
        sp_txt = f"{r.speedup_vs_radv:.2f}x" if r.speedup_vs_radv is not None else "-"
        backend_tr.append(
            "<tr>"
            f"<td><code>{_esc(r.release)}</code></td>"
            f"<td><code>{_esc(r.category)}</code></td>"
            f"<td><code>{_esc(r.workload)}</code></td>"
            f"<td>{_esc(r.backend_label)}</td>"
            f"<td class='num'>{_esc(_fmt_num(r.latency_ms, digits=3))}</td>"
            f"<td class='num'>{_esc(_fmt_num(r.us_per_cb, digits=1))}</td>"
            f"<td class='num'><strong>{_esc(sp_txt)}</strong></td>"
            f"<td><span class='badge {ex_cls}'>{_esc(ex_txt)}</span></td>"
            f"<td><strong>{_esc(r.status)}</strong></td>"
            "</tr>"
        )

    media_tr: list[str] = []
    for m in report.media_rows:
        cpu_pair = (
            f"{_fmt_num(m.get('cpu_pct_hw'), '%', 1)} / {_fmt_num(m.get('cpu_pct_sw'), '%', 1)}"
            if (m.get("cpu_pct_hw") is not None or m.get("cpu_pct_sw") is not None)
            else "-"
        )
        temps = " / ".join(_fmt_num(m.get(k), "", 1) for k in ("gfx_temp_c", "soc_temp_c", "cpu_temp_c"))
        fmt_refs = m.get("pixel_format") or "-"
        if m.get("refs") is not None:
            fmt_refs += f" / refs={m.get('refs')}"
        gpuvm_txt = _fmt_bool(m.get("gpuvm_enabled"), true_str="ON", false_str="OFF")
        ctr = (
            f"{m.get('vcn_decodes_delta') if m.get('vcn_decodes_delta') is not None else '-'} / "
            f"{m.get('vcn_errors_delta') if m.get('vcn_errors_delta') is not None else '-'} / "
            f"{m.get('vcn_resets_delta') if m.get('vcn_resets_delta') is not None else '-'}"
        )
        drain = m.get("bo_drain")
        media_tr.append(
            "<tr>"
            f"<td><code>{_esc(m['release'])}</code></td>"
            f"<td><code>{_esc(m['workload'])}</code></td>"
            f"<td>{_esc(m['codec'])}</td>"
            f"<td>{_esc(m['resolution'])}</td>"
            f"<td class='num'>{_esc(_fmt_num(m.get('decode_fps'), digits=1))}</td>"
            f"<td class='num'>{_esc(_fmt_num(m.get('computed_decode_ms'), digits=3))}</td>"
            f"<td>{_esc(cpu_pair)}</td>"
            f"<td class='num'>{_esc(_fmt_num(m.get('computed_cpu_reduction_pct'), '%', 1))}</td>"
            f"<td class='num'>{_esc(_fmt_num(m.get('stapm_watts'), digits=1))}</td>"
            f"<td>{_esc(temps)}</td>"
            f"<td>{_esc(fmt_refs)}</td>"
            f"<td>{_esc(gpuvm_txt)}</td>"
            f"<td>{_esc(ctr)}</td>"
            f"<td class='num'>{_esc(drain if drain is not None else '-')}</td>"
            f"<td><strong>{_esc(m.get('status', 'PASS'))}</strong></td>"
            "</tr>"
        )

    desktop_tr: list[str] = []
    for d in report.desktop_rows:
        ws_ok = d.get("windowserver_pid_stable")
        ws_cls = "badge-pass" if ws_ok is True else ("badge-fail" if ws_ok is False else "badge-muted")
        ws_txt = _fmt_bool(ws_ok, true_str="Stable", false_str="CHANGED")
        drift_keys = d.get("fault_drift_keys") or []
        fd = d.get("fault_deltas") or {}
        if drift_keys:
            fault_cell = (
                "<span class='badge badge-fail'>"
                + _esc(", ".join(f"{k}={fd.get(k):+d}" for k in drift_keys))
                + "</span>"
            )
            row_cls = " class='row-alert'"
        elif ws_ok is False:
            fault_cell = "<span class='badge badge-fail'>WindowServer PID changed</span>"
            row_cls = " class='row-alert'"
        else:
            fault_cell = "<span class='badge badge-pass'>0 drift</span>"
            row_cls = ""

        desktop_tr.append(
            f"<tr{row_cls}>"
            f"<td><code>{_esc(d['release'])}</code></td>"
            f"<td class='num'>{_esc(_fmt_num(d.get('refresh_hz'), digits=1))}</td>"
            f"<td class='num'>{_esc(_fmt_num(d.get('p50_frame_ms'), digits=2))}</td>"
            f"<td class='num'>{_esc(_fmt_num(d.get('p95_frame_ms'), digits=2))}</td>"
            f"<td class='num'>{_esc(_fmt_num(d.get('p99_frame_ms'), digits=2))}</td>"
            f"<td class='num'>{_esc(_fmt_num(d.get('zc_hit_rate_pct'), '%', 2))}</td>"
            f"<td><span class='badge {ws_cls}'>{_esc(ws_txt)}</span></td>"
            f"<td>{fault_cell}</td>"
            "</tr>"
        )

    fault_matrix_tr: list[str] = []
    for d in report.desktop_rows:
        fd = d.get("fault_deltas") or {}
        tds = [f"<td><code>{_esc(d['release'])}</code></td>"]
        for k in FAULT_SYSCTLS:
            v = fd.get(k)
            if v is None:
                tds.append("<td class='num'>-</td>")
            elif v != 0:
                tds.append(f"<td class='num fault-red'>{v:+d}</td>")
            else:
                tds.append("<td class='num fault-ok'>0</td>")
        fault_matrix_tr.append("<tr>" + "".join(tds) + "</tr>")

    release_notes_tr: list[str] = []
    for r in report.release_notes_rows:
        release_notes_tr.append(
            "<tr>"
            f"<td><code>{_esc(r.get('release', '-'))}</code></td>"
            f"<td><strong>{_esc(r.get('subsystem', '-'))}</strong></td>"
            f"<td><code>{_esc(r.get('workload', '-'))}</code></td>"
            f"<td>{_esc(r.get('radv_baseline', '-'))}</td>"
            f"<td>{_esc(r.get('native', '-'))}</td>"
            f"<td class='num'><strong>{_esc(r.get('speedup_or_delta', '-'))}</strong></td>"
            f"<td>{_esc(r.get('parity', '-'))}</td>"
            f"<td><strong>{_esc(r.get('status', 'PASS'))}</strong></td>"
            "</tr>"
        )

    g1_tr: list[str] = []
    for g in report.g1_rows:
        pix = (
            f"{g.get('exact_pixels') if g.get('exact_pixels') is not None else '-'} / "
            f"{g.get('within_tol_pixels') if g.get('within_tol_pixels') is not None else '-'} / "
            f"{g.get('total_pixels') if g.get('total_pixels') is not None else '-'}"
        )
        pad = (
            f"{g.get('pad_bytes') if g.get('pad_bytes') is not None else '-'}B "
            f"(corrupt={g.get('pad_corruptions') if g.get('pad_corruptions') is not None else '-'})"
        )
        minmax = (
            f"{_fmt_num(g.get('gpu_ms_min'), digits=3)} / {_fmt_num(g.get('gpu_ms_max'), digits=3)}"
            if g.get("gpu_ms_min") is not None
            else "-"
        )
        g1_tr.append(
            "<tr>"
            f"<td><code>{_esc(g.get('release', '-'))}</code></td>"
            f"<td><code>{_esc(g.get('scene', '-'))}</code></td>"
            f"<td>{_esc(g.get('tier') or '-')}</td>"
            f"<td class='num'>{_esc(g.get('runs', 0))}</td>"
            f"<td class='num'>{_esc(_fmt_num(g.get('gpu_ms_median'), digits=3))}</td>"
            f"<td class='num'>{_esc(minmax)}</td>"
            f"<td class='num'>{_esc(_fmt_num(g.get('gpu_ms_spread_pct'), '%', 2))}</td>"
            f"<td>{_esc(pix)}</td>"
            f"<td class='num'>{_esc(g.get('max_delta') if g.get('max_delta') is not None else '-')}</td>"
            f"<td>{_esc(pad)}</td>"
            f"<td>{_esc(_fmt_bool(g.get('fence_ok'), true_str='OK', false_str='MISMATCH'))}</td>"
            f"<td>{_esc(_fmt_bool(g.get('repeatable'), true_str='YES', false_str='NO'))}</td>"
            f"<td><strong>{_esc(g.get('status', 'PASS'))}</strong></td>"
            "</tr>"
        )

    air_nir_tr: list[str] = []
    for a in report.air_nir_rows:
        pb = a.get("pure_buffer_self_contained_pct")
        pb_txt = (
            f"{a.get('pure_buffer_covered')}/{a.get('pure_buffer_total')} ({pb:.1f}%)"
            if pb is not None
            else "-"
        )
        tx = a.get("tex_coverage_pct")
        tx_txt = (
            f"{a.get('tex_covered')}/{a.get('tex_total')} ({tx:.1f}%)"
            + (f" [opt-in={'ON' if a.get('tex_opt_in_enabled') else 'OFF'}]" if a.get("tex_opt_in_enabled") is not None else "")
            if tx is not None
            else "-"
        )
        sp = a.get("native_speedup_vs_radv")
        air_nir_tr.append(
            "<tr>"
            f"<td><code>{_esc(a.get('release', '-'))}</code></td>"
            f"<td class='num'>{_esc(_fmt_num(a.get('radv_compute_ms'), digits=3))}</td>"
            f"<td class='num'>{_esc(_fmt_num(a.get('native_compute_ms'), digits=3))}</td>"
            f"<td class='num'>{_esc(_fmt_num(a.get('native_air_nir_ms'), digits=3))}</td>"
            f"<td class='num'><strong>{_esc(f'{sp:.2f}x' if sp is not None else '-')}</strong></td>"
            f"<td class='num'>{_esc(_fmt_num(a.get('hit_rate_pct'), '%', 1))}</td>"
            f"<td class='num'>{_esc(a.get('compile_failures') if a.get('compile_failures') is not None else '-')}</td>"
            f"<td>{_esc(pb_txt)}</td>"
            f"<td>{_esc(tx_txt)}</td>"
            f"<td class='num'>{_esc(a.get('crashes') if a.get('crashes') is not None else '-')}</td>"
            f"<td><strong>{_esc(a.get('status', 'PASS'))}</strong></td>"
            "</tr>"
        )
    tex_probe_tr: list[str] = []
    for a in report.air_nir_rows:
        for k in a.get("tex_probe") or ():
            sp = k.get("speedup_vs_radv")
            tex_probe_tr.append(
                "<tr>"
                f"<td><code>{_esc(a.get('release', '-'))}</code></td>"
                f"<td><code>{_esc(k.get('kernel', '-'))}</code></td>"
                f"<td class='num'>{_esc(_fmt_num(k.get('radv_ms'), digits=3))}</td>"
                f"<td class='num'>{_esc(_fmt_num(k.get('native_ms'), digits=3))}</td>"
                f"<td class='num'>{_esc(f'{sp:.2f}x' if sp is not None else '-')}</td>"
                f"<td>{_esc(_fmt_bool(k.get('bit_exact'), true_str='Exact', false_str='MISMATCH'))}</td>"
                f"<td><strong>{_esc(k.get('status', 'PASS'))}</strong></td>"
                "</tr>"
            )

    blit_tr: list[str] = []
    blit_case_names: list[str] = []
    for b in report.blit_rows:
        sp = b.get("native_speedup_vs_radv")
        blit_tr.append(
            "<tr>"
            f"<td><code>{_esc(b.get('release', '-'))}</code></td>"
            f"<td class='num'><strong>{_esc(b.get('tests_passed', 0))}/{_esc(b.get('tests_total', 7))}</strong></td>"
            f"<td>{_esc(_fmt_bool(b.get('blit_compute_blit'), true_str='PASS', false_str='FAIL'))}</td>"
            f"<td>{_esc(_fmt_bool(b.get('fallback_unaligned_fill'), true_str='PASS', false_str='FAIL'))}</td>"
            f"<td class='num'>{_esc(_fmt_num(b.get('radv_latency_ms'), digits=3))}</td>"
            f"<td class='num'>{_esc(_fmt_num(b.get('native_latency_ms'), digits=3))}</td>"
            f"<td class='num'><strong>{_esc(f'{sp:.2f}x' if sp is not None else '-')}</strong></td>"
            f"<td class='num'>{_esc(_fmt_num(b.get('throughput_mib_s'), digits=1))}</td>"
            f"<td><strong>{_esc(b.get('status', 'PASS'))}</strong></td>"
            "</tr>"
        )
        for c in b.get("cases") or ():
            if c.get("name") and c["name"] not in blit_case_names:
                blit_case_names.append(c["name"])
    blit_cases_tr: list[str] = []
    for b in report.blit_rows:
        cmap = {c.get("name"): c.get("passed") for c in b.get("cases") or ()}
        cells = "".join(
            f"<td>{_esc(_fmt_bool(cmap.get(n), true_str='PASS', false_str='FAIL'))}</td>"
            for n in blit_case_names
        )
        blit_cases_tr.append(f"<tr><td><code>{_esc(b.get('release', '-'))}</code></td>{cells}</tr>")
    blit_cases_headers = "".join(f"<th><code>{_esc(n)}</code></th>" for n in blit_case_names)

    sensor_tr: list[str] = []
    for s in report.sensor_rows:
        io_clk = (
            f"{_fmt_num(s.get('ioaccel_gpu_core_clock_mhz'), digits=1)} / "
            f"{_fmt_num(s.get('ioaccel_gpu_memory_clock_mhz'), digits=1)}"
        )
        temps = " / ".join(_fmt_num(s.get(k), "", 1) for k in ("gfx_temp_c", "soc_temp_c", "cpu_temp_c"))
        sensor_tr.append(
            "<tr>"
            f"<td><code>{_esc(s.get('release', '-'))}</code></td>"
            f"<td class='num'>{_esc(_fmt_num(s.get('smc_tg0d_c'), digits=2))}</td>"
            f"<td class='num'>{_esc(_fmt_num(s.get('smc_pcpg_w'), digits=2))}</td>"
            f"<td class='num'>{_esc(io_clk)}</td>"
            f"<td class='num'>{_esc(_fmt_num(s.get('ioaccel_temp_c'), digits=2))}</td>"
            f"<td class='num'>{_esc(_fmt_num(s.get('ioaccel_total_power_w'), digits=2))}</td>"
            f"<td class='num'>{_esc(_fmt_num(s.get('gfxclk_mhz'), digits=1))}</td>"
            f"<td class='num'>{_esc(_fmt_num(s.get('gpu_busy_pct'), digits=1))}</td>"
            f"<td class='num'>{_esc(_fmt_num(s.get('apu_watts'), digits=2))}</td>"
            f"<td>{_esc(temps)}</td>"
            "</tr>"
        )

    g1_metal_tr: list[str] = []
    for gm in report.g1_metal_rows:
        px = (
            f"{gm.get('exact_pixels') if gm.get('exact_pixels') is not None else '-'} / "
            f"{gm.get('pixels') if gm.get('pixels') is not None else '-'}"
        )
        g1_metal_tr.append(
            "<tr>"
            f"<td><code>{_esc(gm.get('release', '-'))}</code></td>"
            f"<td><code>{_esc(gm.get('scene', '-'))}</code></td>"
            f"<td><code>{_esc(gm.get('mode', '-'))}</code></td>"
            f"<td class='num'>{_esc(px)}</td>"
            f"<td class='num'>{_esc(_fmt_num(gm.get('elapsed_ms'), digits=3))}</td>"
            f"<td class='num'>{_esc(gm.get('gpu_calls') if gm.get('gpu_calls') is not None else '-')}</td>"
            f"<td><strong>{_esc(gm.get('status', 'PASS'))}</strong></td>"
            "</tr>"
        )

    g2_tr: list[str] = []
    for g2 in report.g2_rows:
        px = (
            f"{g2.get('exact_pixels') if g2.get('exact_pixels') is not None else '-'} / "
            f"{g2.get('total_pixels') if g2.get('total_pixels') is not None else '-'}"
        )
        g2_tr.append(
            "<tr>"
            f"<td><code>{_esc(g2.get('release', '-'))}</code></td>"
            f"<td><code>{_esc(g2.get('probe', '-'))}</code></td>"
            f"<td><code>{_esc(g2.get('scene', '-'))}</code></td>"
            f"<td><code>{_esc(g2.get('mode', '-'))}</code></td>"
            f"<td class='num'>{_esc(g2.get('rt_count') if g2.get('rt_count') is not None else '-')}</td>"
            f"<td class='num'>{_esc(_fmt_num(g2.get('gpu_ms'), digits=3))}</td>"
            f"<td class='num'>{_esc(px)}</td>"
            f"<td>{_esc(_fmt_bool(g2.get('fence_ok'), true_str='OK', false_str='MISMATCH'))}</td>"
            f"<td>{_esc(_fmt_bool(g2.get('depth_write_ok'), true_str='OK', false_str='MISSING'))}</td>"
            f"<td>{_esc(_fmt_bool(g2.get('fail_closed_ok'), true_str='PASS', false_str='FAIL'))}</td>"
            f"<td><strong>{_esc(g2.get('status', 'PASS'))}</strong></td>"
            "</tr>"
        )

    tess_tr: list[str] = []
    for tg in report.tess_gate_rows:
        synth = (
            f"{tg.get('offline_synth_checks_passed')}/{tg.get('offline_synth_checks_total')}"
            if tg.get("offline_synth_checks_total") is not None
            else "-"
        )
        wiring = (
            f"{tg.get('offline_wiring_tests_passed')}/{tg.get('offline_wiring_tests_total')}"
            if tg.get("offline_wiring_tests_total") is not None
            else "-"
        )
        hk = tg.get("hang_kills_delta")
        hk_txt = f"{hk:+d}" if isinstance(hk, int) and hk != 0 else ("0" if hk == 0 else "-")
        tess_tr.append(
            "<tr>"
            f"<td><code>{_esc(tg.get('release', '-'))}</code></td>"
            f"<td><code>{_esc(synth)}</code></td>"
            f"<td><code>{_esc(wiring)}</code></td>"
            f"<td>{_esc(_fmt_bool(tg.get('spirv_val_passed'), true_str='PASS', false_str='FAIL'))}</td>"
            f"<td>{_esc(_fmt_bool(tg.get('live_executed'), true_str='YES', false_str='NO'))}</td>"
            f"<td class='num'>{_esc(hk_txt)}</td>"
            f"<td>{_esc(_fmt_bool(tg.get('offline_ready'), true_str='YES', false_str='NO'))}</td>"
            f"<td>{_esc(_fmt_bool(tg.get('controlled_live_ready'), true_str='YES', false_str='NO'))}</td>"
            f"<td><strong>{_esc(tg.get('status', 'PASS'))}</strong></td>"
            "</tr>"
        )

    reg_html = ""
    if report.regressions:
        reg_rows = []
        for reg in report.regressions:
            dp = f"{reg.delta_pct:+.2f}%" if reg.delta_pct is not None else "-"
            reg_rows.append(
                "<tr class='row-alert'>"
                f"<td><span class='badge badge-fail'>{_esc(reg.severity)}</span></td>"
                f"<td><code>{_esc(reg.category)}</code></td>"
                f"<td><code>{_esc(reg.metric)}</code></td>"
                f"<td><code>{_esc(reg.baseline_value)}</code> &rarr; <code>{_esc(reg.candidate_value)}</code></td>"
                f"<td class='num'>{_esc(dp)}</td>"
                f"<td>{_esc(reg.message)}</td>"
                "</tr>"
            )
        reg_html = (
            "<table><thead><tr><th>Severity</th><th>Category</th><th>Metric</th>"
            "<th>Baseline &rarr; Candidate</th><th>Delta</th><th>Details</th></tr></thead>"
            f"<tbody>{''.join(reg_rows)}</tbody></table>"
        )
    else:
        reg_html = (
            "<p class='ok-banner'>All stability, 7-fault sysctl, bit-exactness, and "
            "release-over-release regression checks <strong>PASSED</strong>.</p>"
        )

    fault_headers = "".join(f"<th><code>{_esc(k.replace('debug.', ''))}</code></th>" for k in FAULT_SYSCTLS)

    return f"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8" />
<meta name="viewport" content="width=device-width, initial-scale=1" />
<title>NullArc Performance &amp; Stability Benchmark Dashboard</title>
<style>
  :root {{
    color-scheme: light dark;
    --bg: #f8fafc;
    --card: #ffffff;
    --text: #0f172a;
    --muted: #475569;
    --border: #e2e8f0;
    --grid: #e2e8f0;
    --pass-bg: #dcfce7;
    --pass-fg: #166534;
    --fail-bg: #fee2e2;
    --fail-fg: #991b1b;
    --alert-row: #fef2f2;
    --code-bg: #f1f5f9;
    --accent: #2563eb;
  }}
  @media (prefers-color-scheme: dark) {{
    :root {{
      --bg: #0b1120;
      --card: #111827;
      --text: #f1f5f9;
      --muted: #94a3b8;
      --border: #1e293b;
      --grid: #1e293b;
      --pass-bg: #052e16;
      --pass-fg: #86efac;
      --fail-bg: #450a0a;
      --fail-fg: #fca5a5;
      --alert-row: #2a0a0a;
      --code-bg: #1e293b;
      --accent: #60a5fa;
    }}
  }}
  * {{ box-sizing: border-box; }}
  body {{
    margin: 0;
    padding: 24px;
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, Helvetica, Arial, sans-serif;
    background: var(--bg);
    color: var(--text);
    line-height: 1.5;
  }}
  .container {{ max-width: 1180px; margin: 0 auto; }}
  header {{
    display: flex;
    flex-wrap: wrap;
    justify-content: space-between;
    align-items: center;
    gap: 12px;
    margin-bottom: 20px;
    padding: 20px;
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 12px;
  }}
  h1 {{ margin: 0 0 6px 0; font-size: 1.5rem; }}
  h2 {{ margin: 0 0 12px 0; font-size: 1.15rem; }}
  .meta {{ color: var(--muted); font-size: 0.875rem; }}
  .badges {{ display: flex; gap: 8px; flex-wrap: wrap; }}
  .badge {{
    display: inline-block;
    padding: 3px 10px;
    border-radius: 999px;
    font-size: 0.78rem;
    font-weight: 700;
    letter-spacing: 0.02em;
  }}
  .badge-pass {{ background: var(--pass-bg); color: var(--pass-fg); }}
  .badge-fail {{ background: var(--fail-bg); color: var(--fail-fg); }}
  .badge-muted {{ background: var(--code-bg); color: var(--muted); }}
  .card {{
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 12px;
    padding: 18px 20px;
    margin-bottom: 18px;
    overflow-x: auto;
  }}
  .charts-grid {{
    display: grid;
    grid-template-columns: repeat(auto-fit, minmax(480px, 1fr));
    gap: 16px;
    margin-bottom: 18px;
  }}
  table {{ width: 100%; border-collapse: collapse; font-size: 0.875rem; }}
  th, td {{ padding: 8px 10px; border-bottom: 1px solid var(--border); text-align: left; }}
  th {{ font-weight: 600; color: var(--muted); font-size: 0.8rem; text-transform: uppercase; letter-spacing: 0.03em; }}
  td.num {{ text-align: right; font-variant-numeric: tabular-nums; }}
  code {{
    background: var(--code-bg);
    padding: 1px 5px;
    border-radius: 4px;
    font-family: ui-monospace, SFMono-Regular, Menlo, Monaco, Consolas, monospace;
    font-size: 0.82em;
  }}
  tr.row-alert {{ background: var(--alert-row); }}
  td.fault-red {{
    background: var(--fail-bg);
    color: var(--fail-fg);
    font-weight: 800;
  }}
  td.fault-ok {{ color: var(--pass-fg); font-weight: 600; }}
  .ok-banner {{
    margin: 0;
    padding: 12px 14px;
    border-radius: 8px;
    background: var(--pass-bg);
    color: var(--pass-fg);
  }}
  .svg-chart {{ display: block; width: 100%; height: auto; }}
  .svg-title {{ fill: var(--text); font-size: 14px; font-weight: 700; }}
  .svg-subtitle {{ fill: var(--muted); font-size: 11px; }}
  .svg-label {{ fill: var(--text); font-size: 11px; font-family: ui-monospace, SFMono-Regular, Menlo, monospace; }}
  .svg-val {{ fill: var(--text); font-size: 11px; font-weight: 600; font-variant-numeric: tabular-nums; }}
  .svg-axis {{ fill: var(--muted); font-size: 10px; }}
  .svg-grid {{ stroke: var(--grid); stroke-width: 1; stroke-dasharray: 2 3; }}
  .svg-ref-line {{ stroke: #ef4444; stroke-width: 1.5; stroke-dasharray: 4 3; }}
  .svg-ref-label {{ fill: #ef4444; font-size: 10px; font-weight: 700; }}
  footer {{ text-align: center; color: var(--muted); font-size: 0.78rem; margin-top: 20px; }}
</style>
</head>
<body>
<div class="container">
  <header>
    <div>
      <h1>NullArc Performance &amp; Stability Benchmark Dashboard</h1>
      <div class="meta">
        Schema: <code>{_esc(report.schema)}</code> &middot;
        Generated: <code>{_esc(report.generated_utc)}</code> &middot;
        Releases: {' '.join(f'<code>{_esc(r)}</code>' for r in report.releases)}
      </div>
    </div>
    <div class="badges">
      <span class="badge {verdict_cls}">VERDICT: {verdict_txt}</span>
      <span class="badge {fault_cls}">{fault_txt}</span>
    </div>
  </header>

  <section class="card">
    <h2>Regression &amp; Stability Gate</h2>
    {reg_html}
  </section>

  <section class="charts-grid">
    {f'<div class="card">{svg_speedup}</div>' if svg_speedup else ''}
    {f'<div class="card">{svg_latency}</div>' if svg_latency else ''}
    {f'<div class="card">{svg_g1}</div>' if svg_g1 else ''}
    {f'<div class="card">{svg_media}</div>' if svg_media else ''}
    {f'<div class="card">{svg_desktop}</div>' if svg_desktop else ''}
  </section>

  <section class="card">
    <h2>Release Notes Comparison (RADV vs Native)</h2>
    {'<table><thead><tr><th>Release</th><th>Subsystem</th><th>Workload</th><th>RADV / Baseline</th><th>Native</th><th>Speedup / Delta</th><th>Parity</th><th>Status</th></tr></thead><tbody>' + ''.join(release_notes_tr) + '</tbody></table>' if release_notes_tr else '<p class="meta">No RADV-vs-Native comparison rows available.</p>'}
  </section>

  <section class="card">
    <h2>Compute / Blit / Render Backend Comparison</h2>
    {'<table><thead><tr><th>Release</th><th>Category</th><th>Workload</th><th>Backend</th><th>Latency (ms)</th><th>us/CB</th><th>Speedup vs RADV</th><th>Exactness</th><th>Status</th></tr></thead><tbody>' + ''.join(backend_tr) + '</tbody></table>' if backend_tr else '<p class="meta">No backend benchmark rows in provided snapshots.</p>'}
  </section>

  <section class="card">
    <h2>Native Render G1 Multi-Layer Compositor (4 Scenes, 3-Run Repeatability)</h2>
    {'<table><thead><tr><th>Release</th><th>Scene</th><th>Tier</th><th>Runs</th><th>Median GPU (ms)</th><th>Min / Max (ms)</th><th>Spread</th><th>Exact / Within-Tol / Pixels</th><th>Max Delta</th><th>Pad Bytes (Corruptions)</th><th>Fence</th><th>Repeatable</th><th>Status</th></tr></thead><tbody>' + ''.join(g1_tr) + '</tbody></table>' if g1_tr else '<p class="meta">No Native Render G1 scene rows in provided snapshots.</p>'}
    {('<h3 style="margin-top:16px;font-size:0.95rem;">Native Render G1 Metal Opt-In API Probe (PR #127)</h3><table><thead><tr><th>Release</th><th>Scene</th><th>Mode</th><th>Exact / Pixels</th><th>Elapsed (ms)</th><th>GPU Calls</th><th>Status</th></tr></thead><tbody>' + ''.join(g1_metal_tr) + '</tbody></table>') if g1_metal_tr else ''}
  </section>

  {('<section class="card"><h2>Native Render G2 3D Probes (PR #124 / #129)</h2><table><thead><tr><th>Release</th><th>Probe</th><th>Scene</th><th>Mode</th><th>RTs</th><th>GPU (ms)</th><th>Exact / Pixels</th><th>Fence</th><th>Depth Write</th><th>Fail-Closed</th><th>Status</th></tr></thead><tbody>' + ''.join(g2_tr) + '</tbody></table></section>') if g2_tr else ''}

  {('<section class="card"><h2>Tessellation Safety Regression Gate (Post-PR #128)</h2><table><thead><tr><th>Release</th><th>Offline Synth</th><th>Offline Wiring</th><th>spirv-val</th><th>Live Executed</th><th>hang_kills Delta</th><th>Offline Ready</th><th>Controlled Live Ready</th><th>Status</th></tr></thead><tbody>' + ''.join(tess_tr) + '</tbody></table></section>') if tess_tr else ''}

  <section class="card">
    <h2>Stage 3 AIR&rarr;NIR Compute &amp; 2D Texture Opt-In (NVMTL_AIR_COMPILER_TEX=1)</h2>
    {'<table><thead><tr><th>Release</th><th>RADV (ms)</th><th>Native (ms)</th><th>Air-&gt;NIR (ms)</th><th>Speedup vs RADV</th><th>Hit Rate</th><th>Compile Failures</th><th>Self-Contained PB Coverage</th><th>2D Tex Coverage</th><th>Crashes</th><th>Status</th></tr></thead><tbody>' + ''.join(air_nir_tr) + '</tbody></table>' if air_nir_tr else '<p class="meta">No Stage 3 AIR-&gt;NIR / 2D texture rows in provided snapshots.</p>'}
    {('<h3 style="margin-top:16px;font-size:0.95rem;">metal_air_tex_probe 2D Texture Comparison (Optional)</h3><table><thead><tr><th>Release</th><th>Kernel</th><th>RADV (ms)</th><th>Native (ms)</th><th>Speedup</th><th>Bit-Exact</th><th>Status</th></tr></thead><tbody>' + ''.join(tex_probe_tr) + '</tbody></table>') if tex_probe_tr else ''}
  </section>

  <section class="card">
    <h2>P3B Native Blit &amp; Cross-Queue Coherence (7/7 Suite)</h2>
    {'<table><thead><tr><th>Release</th><th>Tests Passed</th><th>blit_compute_blit</th><th>fallback_unaligned_fill</th><th>RADV (ms)</th><th>Native (ms)</th><th>Speedup vs RADV</th><th>Throughput (MiB/s)</th><th>Status</th></tr></thead><tbody>' + ''.join(blit_tr) + '</tbody></table>' if blit_tr else '<p class="meta">No P3B native blit suite rows in provided snapshots.</p>'}
    {('<h3 style="margin-top:16px;font-size:0.95rem;">P3B Per-Case Matrix</h3><table><thead><tr><th>Release</th>' + blit_cases_headers + '</tr></thead><tbody>' + ''.join(blit_cases_tr) + '</tbody></table>') if blit_cases_tr else ''}
  </section>

  <section class="card">
    <h2>Media &amp; Power (VCN 4.0.2 &mdash; 4K GPUVM &amp; 1080p AV1)</h2>
    {'<table><thead><tr><th>Release</th><th>Workload</th><th>Codec</th><th>Res</th><th>Decode FPS</th><th>Decode (ms)</th><th>CPU% (HW / SW)</th><th>CPU Red.</th><th>STAPM (W)</th><th>GFX / SoC / CPU (&deg;C)</th><th>Pix Fmt / Refs</th><th>GPUVM</th><th>Dec / Err / Rst &Delta;</th><th>BO Drain</th><th>Status</th></tr></thead><tbody>' + ''.join(media_tr) + '</tbody></table>' if media_tr else '<p class="meta">No VCN media benchmark rows in provided snapshots.</p>'}
  </section>

  <section class="card">
    <h2>GPU Sensor Telemetry (SMCPhxSensor TG0D/PCPG + IOAccelerator + PhxBringup)</h2>
    {'<table><thead><tr><th>Release</th><th>SMC TG0D (&deg;C)</th><th>SMC PCPG (W)</th><th>IOAccel Core / Mem (MHz)</th><th>IOAccel Temp (&deg;C)</th><th>IOAccel Power (W)</th><th>GFXCLK (MHz)</th><th>Busy (%)</th><th>APU (W)</th><th>GFX / SoC / CPU (&deg;C)</th></tr></thead><tbody>' + ''.join(sensor_tr) + '</tbody></table>' if sensor_tr else '<p class="meta">No GPU sensor telemetry rows in provided snapshots.</p>'}
  </section>

  <section class="card">
    <h2>120 Hz WindowServer Smoothness &amp; 7-Fault Sysctl Gate</h2>
    <table>
      <thead>
        <tr><th>Release</th><th>Refresh (Hz)</th><th>P50 (ms)</th><th>P95 (ms)</th><th>P99 (ms)</th><th>ZC Hit Rate</th><th>WS PID</th><th>Fault Gate</th></tr>
      </thead>
      <tbody>{''.join(desktop_tr)}</tbody>
    </table>
    <h3 style="margin-top:16px;font-size:0.95rem;">7-Fault Sysctl Delta Matrix</h3>
    <table>
      <thead><tr><th>Release</th>{fault_headers}</tr></thead>
      <tbody>{''.join(fault_matrix_tr)}</tbody>
    </table>
  </section>

  <footer>
    Self-contained offline NullArc Benchmark Dashboard &middot; Zero external dependencies &middot; PII scrubbed
  </footer>
</div>
</body>
</html>
"""


# --------------------------------------------------------------------------- #
# End-to-End Pipeline & Sanitized Output Writer
# --------------------------------------------------------------------------- #

def _scrub_snapshot(
    snap: BenchmarkSnapshot,
    *,
    extra_usernames: Sequence[str] = (),
    extra_hostnames: Sequence[str] = (),
    extra_serials: Sequence[str] = (),
) -> BenchmarkSnapshot:
    """Scrub PII from every snapshot field, preserving all Wave 4-6 structures."""
    clean_dict = scrub_pii_obj(
        snap.to_dict(),
        usernames=extra_usernames,
        hostnames=extra_hostnames,
        serials=extra_serials,
        scrub_uuids=True,
    )
    return _snapshot_from_normalized_dict(clean_dict)


def _generate_from_snapshots(
    snapshots: Sequence[BenchmarkSnapshot],
    *,
    fail_on_regression_pct: float | None = None,
    out_md: str | pathlib.Path | None = None,
    out_html: str | pathlib.Path | None = None,
    out_json: str | pathlib.Path | None = None,
    extra_usernames: Sequence[str] = (),
    extra_hostnames: Sequence[str] = (),
    extra_serials: Sequence[str] = (),
    generated_utc: str | None = None,
) -> tuple[DashboardReport, str, str, str]:
    """Aggregate pre-loaded snapshots, scrub PII, and write Markdown/HTML/JSON."""
    clean_snapshots = [
        _scrub_snapshot(
            s,
            extra_usernames=extra_usernames,
            extra_hostnames=extra_hostnames,
            extra_serials=extra_serials,
        )
        for s in snapshots
    ]
    if not clean_snapshots:
        raise ValueError("At least one benchmark snapshot is required")

    report = aggregate_dashboard(
        clean_snapshots,
        fail_on_regression_pct=fail_on_regression_pct,
        generated_utc=generated_utc,
    )

    md_text = scrub_pii_text(
        render_markdown(report),
        usernames=extra_usernames,
        hostnames=extra_hostnames,
        serials=extra_serials,
        scrub_uuids=True,
    )
    html_text = scrub_pii_text(
        render_html(report),
        usernames=extra_usernames,
        hostnames=extra_hostnames,
        serials=extra_serials,
        scrub_uuids=True,
    )
    sanitized_report_dict = scrub_pii_obj(
        report.to_dict(),
        usernames=extra_usernames,
        hostnames=extra_hostnames,
        serials=extra_serials,
        scrub_uuids=True,
    )
    json_text = scrub_pii_text(
        json.dumps(sanitized_report_dict, indent=2, sort_keys=True) + "\n",
        usernames=extra_usernames,
        hostnames=extra_hostnames,
        serials=extra_serials,
        scrub_uuids=True,
    )

    if out_md:
        p = pathlib.Path(out_md)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(md_text, encoding="utf-8")
    if out_html:
        p = pathlib.Path(out_html)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(html_text, encoding="utf-8")
    if out_json:
        p = pathlib.Path(out_json)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(json_text, encoding="utf-8")

    return report, md_text, html_text, json_text


def generate_dashboard(
    inputs: Sequence[str | pathlib.Path],
    *,
    release_names: Sequence[str] = (),
    fail_on_regression_pct: float | None = None,
    out_md: str | pathlib.Path | None = None,
    out_html: str | pathlib.Path | None = None,
    out_json: str | pathlib.Path | None = None,
    extra_usernames: Sequence[str] = (),
    extra_hostnames: Sequence[str] = (),
    extra_serials: Sequence[str] = (),
    generated_utc: str | None = None,
) -> tuple[DashboardReport, str, str, str]:
    """Load input JSON snapshots, aggregate, scrub PII, and write Markdown/HTML/JSON."""
    if release_names and len(release_names) != len(inputs):
        raise ValueError("--release-name count must match --inputs count when specified")

    snapshots: list[BenchmarkSnapshot] = []
    for idx, path in enumerate(inputs):
        override = release_names[idx] if release_names else None
        snapshots.append(load_snapshot_file(path, release_override=override))

    return _generate_from_snapshots(
        snapshots,
        fail_on_regression_pct=fail_on_regression_pct,
        out_md=out_md,
        out_html=out_html,
        out_json=out_json,
        extra_usernames=extra_usernames,
        extra_hostnames=extra_hostnames,
        extra_serials=extra_serials,
        generated_utc=generated_utc,
    )


def _snapshot_from_normalized_dict(d: Mapping[str, Any]) -> BenchmarkSnapshot:
    backends = tuple(
        BackendBenchEntry(
            workload=str(b["workload"]),
            backend=str(b["backend"]),
            category=str(b.get("category", "compute")),
            latency_ms=_to_float(b.get("latency_ms")),
            us_per_cb=_to_float(b.get("us_per_cb")),
            throughput=_to_float(b.get("throughput")),
            throughput_unit=str(b.get("throughput_unit", "")),
            bit_exact=_to_bool(b.get("bit_exact")),
            status=str(b.get("status", "PASS")),
            notes=str(b.get("notes", "")),
        )
        for b in (d.get("backends") or ())
    )
    media = tuple(
        MediaBenchEntry(
            workload=str(m["workload"]),
            codec=str(m.get("codec", "")),
            resolution=str(m.get("resolution", "")),
            decode_fps=_to_float(m.get("decode_fps")),
            cpu_pct_hw=_to_float(m.get("cpu_pct_hw")),
            cpu_pct_sw=_to_float(m.get("cpu_pct_sw")),
            cpu_reduction_pct=_to_float(m.get("cpu_reduction_pct")),
            stapm_watts=_to_float(m.get("stapm_watts")),
            gfx_temp_c=_to_float(m.get("gfx_temp_c")),
            soc_temp_c=_to_float(m.get("soc_temp_c")),
            cpu_temp_c=_to_float(m.get("cpu_temp_c")),
            vcn_decodes_delta=_to_int(m.get("vcn_decodes_delta")),
            bit_exact=_to_bool(m.get("bit_exact")),
            status=str(m.get("status", "PASS")),
            notes=str(m.get("notes", "")),
            decode_ms=_to_float(m.get("decode_ms")),
            pixel_format=str(m.get("pixel_format") or ""),
            refs=_to_int(m.get("refs")),
            gpuvm_enabled=_to_bool(m.get("gpuvm_enabled")),
            vcn_errors_delta=_to_int(m.get("vcn_errors_delta")),
            vcn_resets_delta=_to_int(m.get("vcn_resets_delta")),
            bo_drain=_to_int(m.get("bo_drain")),
        )
        for m in (d.get("media") or ())
    )
    g1_scenes = tuple(
        _g1_result_from_dict(g) for g in (d.get("g1_scenes") or ()) if isinstance(g, Mapping)
    )
    g1_metal_scenes = tuple(
        _g1_metal_result_from_dict(g) for g in (d.get("g1_metal_scenes") or ()) if isinstance(g, Mapping)
    )
    g2_scenes = tuple(
        _g2_result_from_dict(g) for g in (d.get("g2_scenes") or ()) if isinstance(g, Mapping)
    )
    tess_gate: TessellationSafetyGateReport | None = None
    if isinstance(d.get("tess_gate"), Mapping):
        tess_gate = _tess_gate_from_dict(d["tess_gate"])  # type: ignore[arg-type]
    blit_suite: BlitSuiteReport | None = None
    if isinstance(d.get("blit_suite"), Mapping):
        blit_suite = _blit_report_from_dict(d["blit_suite"])  # type: ignore[arg-type]
    air_nir: AirNirReport | None = None
    if isinstance(d.get("air_nir"), Mapping):
        air_nir = _air_nir_from_dict(d["air_nir"])  # type: ignore[arg-type]
    sensors: GpuSensorTelemetry | None = None
    if isinstance(d.get("sensors"), Mapping):
        sensors = _sensors_from_dict(d["sensors"])  # type: ignore[arg-type]
    dd = d.get("desktop") if isinstance(d.get("desktop"), Mapping) else {}
    raw_fd = dd.get("fault_deltas") if isinstance(dd.get("fault_deltas"), Mapping) else {}
    fault_deltas = {str(k): _to_int(v) for k, v in raw_fd.items()}
    desktop = DesktopSmoothnessMetrics(
        refresh_hz=_to_float(dd.get("refresh_hz")),
        p50_frame_ms=_to_float(dd.get("p50_frame_ms")),
        p95_frame_ms=_to_float(dd.get("p95_frame_ms")),
        p99_frame_ms=_to_float(dd.get("p99_frame_ms")),
        zc_hit_rate_pct=_to_float(dd.get("zc_hit_rate_pct")),
        zc_flips=_to_int(dd.get("zc_flips")),
        zc_fallbacks=_to_int(dd.get("zc_fallbacks")),
        vbl_late_avg_us=_to_float(dd.get("vbl_late_avg_us")),
        windowserver_pid_stable=_to_bool(dd.get("windowserver_pid_stable")),
        fault_deltas=fault_deltas,
    )
    return BenchmarkSnapshot(
        release=str(d.get("release", "unknown")),
        source_format=str(d.get("source_format", "benchmark-snapshot")),
        source_label=str(d.get("source_label", "input")),
        timestamp_utc=str(d.get("timestamp_utc", "")),
        git_commit=str(d.get("git_commit", "")),
        hardware=str(d.get("hardware", "Radeon 780M (gfx1103)")),
        macos_version=str(d.get("macos_version", "")),
        kext_build=_to_int(d.get("kext_build")),
        wave32_interlock=_to_bool(d.get("wave32_interlock")),
        backends=backends,
        media=media,
        desktop=desktop,
        notes=str(d.get("notes", "")),
        g1_scenes=g1_scenes,
        g1_metal_scenes=g1_metal_scenes,
        g2_scenes=g2_scenes,
        tess_gate=tess_gate,
        blit_suite=blit_suite,
        air_nir=air_nir,
        sensors=sensors,
        mode=str(d.get("mode") or "live"),
    )


# --------------------------------------------------------------------------- #
# Wave 4-6 Dry-Run Synthetic Fixture, Report Import Overlays & Live Guard
# --------------------------------------------------------------------------- #

WAVE32_RADV_PERFTEST_TOKEN = "cswave32"


def _dry_run_g1_fixture() -> str:
    """Synthetic G1-LIVE-REPORT style fixture covering 4 scenes x 3 runs (0 GPU)."""
    lines: list[str] = [
        "# G1-LIVE-REPORT-V0400-DRYRUN (synthetic fixture, 0 GPU submissions)",
        "run=1",
        "LIVE [ws-desktop-bg-window  ] PASS tier=g1a gpu=0.182ms fence=OK pixels=65536 exact=65500 within_tol=65536(tol=8) max_delta=1 pad=0B(corrupt=0)",
        "LIVE [ws-three-layer-stack  ] PASS tier=g1b gpu=0.264ms fence=OK pixels=65536 exact=65480 within_tol=65536(tol=12) max_delta=9 pad=44800B(corrupt=0)",
        "LIVE [ws-rounded-window-clip] PASS tier=g1b gpu=0.171ms fence=OK pixels=65536 exact=65536 within_tol=65536(tol=8) max_delta=0 pad=0B(corrupt=0)",
        "LIVE [ws-fallback-rejection ] PASS fail-closed refused ib=0dw mask=0x38 (msaa,depth_stencil,tiled_surface) tier=g1b fence=OK pad=0B(corrupt=0)",
        "run=2",
        "LIVE [ws-desktop-bg-window  ] PASS tier=g1a gpu=0.179ms fence=OK pixels=65536 exact=65508 within_tol=65536(tol=8) max_delta=3 pad=0B(corrupt=0)",
        "LIVE [ws-three-layer-stack  ] PASS tier=g1b gpu=0.271ms fence=OK pixels=65536 exact=65476 within_tol=65536(tol=12) max_delta=10 pad=44800B(corrupt=0)",
        "LIVE [ws-rounded-window-clip] PASS tier=g1b gpu=0.168ms fence=OK pixels=65536 exact=65536 within_tol=65536(tol=8) max_delta=0 pad=0B(corrupt=0)",
        "LIVE [ws-fallback-rejection ] PASS fail-closed refused ib=0dw mask=0x38 (msaa,depth_stencil,tiled_surface) tier=g1b fence=OK pad=0B(corrupt=0)",
        "run=3",
        "LIVE [ws-desktop-bg-window  ] PASS tier=g1a gpu=0.184ms fence=OK pixels=65536 exact=65490 within_tol=65536(tol=8) max_delta=4 pad=0B(corrupt=0)",
        "LIVE [ws-three-layer-stack  ] PASS tier=g1b gpu=0.259ms fence=OK pixels=65536 exact=65484 within_tol=65536(tol=12) max_delta=8 pad=44800B(corrupt=0)",
        "LIVE [ws-rounded-window-clip] PASS tier=g1b gpu=0.174ms fence=OK pixels=65536 exact=65536 within_tol=65536(tol=8) max_delta=0 pad=0B(corrupt=0)",
        "LIVE [ws-fallback-rejection ] PASS fail-closed refused ib=0dw mask=0x38 (msaa,depth_stencil,tiled_surface) tier=g1b fence=OK pad=0B(corrupt=0)",
    ]
    return "\n".join(lines) + "\n"


def _dry_run_blit_fixture() -> str:
    return "\n".join(
        [
            "# P3B native blit 7/7 suite (synthetic fixture, 0 GPU submissions)",
            "radv_latency_ms=4.800 ms",
            "native_latency_ms=1.900 ms",
            "throughput=2140.0 MiB/s",
            "PASS test 1: copyFromBuffer 4MiB bit-exact",
            "PASS test 2: fillBuffer 4MiB bit-exact",
            "PASS tests 3/4/5: Buffer -> 2D Linear Tex -> 2D Linear Tex -> Buffer",
            "PASS test 6: Blit -> Compute -> Blit chained + single-CB coherency",
            "PASS test 7: fail-closed fallback (unaligned fill + tiled 2D texture)",
            "native_blit_metal_e2e: ALL PASS",
        ]
    ) + "\n"


def _dry_run_air_nir_fixture() -> str:
    return "\n".join(
        [
            "# Stage 3 AIR->NIR compute + Phase 10 2D texture opt-in (synthetic fixture, 0 GPU submissions)",
            "NVMTL_AIR_COMPILER=nir",
            "NVMTL_AIR_COMPILER_TEX=1",
            "radv_compute_ms=0.950",
            "native_compute_ms=0.645",
            "native_air_nir_ms=0.610",
            "air_nir_attempts=417",
            "air_nir_hits=417",
            "air_nir_fallbacks=0",
            "compile_failures=0",
            "crashes=0",
            "self-contained pure-buffer coverage: 894/900 (99.3%)",
            "pure-buffer overall corpus coverage: 882/1196 (73.7%)",
            "2D texture opt-in coverage: 541/744 (72.7%)",
            "tex_copy_f32: radv=0.420 ms native=0.310 ms bit_exact=exact PASS",
            "tex_sample_f32: radv=0.510 ms native=0.365 ms bit_exact=exact PASS",
            "RESULT: PASS",
        ]
    ) + "\n"


def _dry_run_vcn_fixture() -> str:
    return "\n".join(
        [
            "# VCN 4.0.2 4K GPUVM + AV1 1080p (synthetic fixture, 0 GPU submissions)",
            "[INFO] live counters: decodes 10->610 encodes 0->0 errors 0->0 resets 0->0",
            "gpuvm=1",
            "bo_drain=0",
            "4K H.264 decode: fps=118.5 ms=8.44 refs=4 NV12 gpuvm=1 decodes_delta=120 errors_delta=0 resets_delta=0 bo_drain=0 bit_exact=PASS cpu_hw=8.5% cpu_sw=37.2% stapm=16.4 gfx_temp=43.2 status=PASS",
            "4K HEVC 8-bit decode: fps=104.2 ms=9.60 refs=4 NV12 gpuvm=1 decodes_delta=120 errors_delta=0 resets_delta=0 bo_drain=0 bit_exact=PASS cpu_hw=9.1% cpu_sw=41.0% stapm=17.1 gfx_temp=44.0 status=PASS",
            "4K HEVC Main10 decode: fps=92.8 ms=10.78 refs=4 P010 gpuvm=1 decodes_delta=120 errors_delta=0 resets_delta=0 bo_drain=0 bit_exact=PASS cpu_hw=11.4% cpu_sw=52.3% stapm=18.6 gfx_temp=45.3 status=PASS",
            "AV1 1080p decode: fps=189.4 ms=5.28 refs=4 NV12 gpuvm=1 decodes_delta=240 errors_delta=0 resets_delta=0 bo_drain=0 bit_exact=PASS cpu_hw=7.2% cpu_sw=33.8% stapm=14.2 gfx_temp=41.8 status=PASS",
        ]
    ) + "\n"


def _dry_run_sensors_fixture() -> str:
    return "\n".join(
        [
            "# GPU sensors (synthetic fixture): SMCPhxSensor TG0D/PCPG + IOAccelerator + PhxBringup",
            "SMCPhxSensor TG0D=41.25 C PCPG=14.80 W",
            '"GPU Core Clock" = 1800',
            '"GPU Memory Clock" = 1200',
            '"Temperature(C)" = 41.0',
            '"Total Power(W)" = 14.5',
            "debug.phx_pm_gfxclk=1800",
            "debug.phx_pm_busy=27.5",
            "debug.phx_pm_apu_mw=18900",
            "debug.phx_pm_gfx_temp=4125",
        ]
    ) + "\n"


def _dry_run_g1_metal_fixture() -> str:
    return "\n".join(
        [
            "metal_native_render_g1_probe: MODE=dry-run gpu_calls=0 state=skipped",
            "env: NVMTL_RENDER_BACKEND=native NVMTL_RENDER_ALLOW_PROC=metal_native_render_g1_probe NVMTL_AIR_GRAPHICS_COMPILER=nir render_mode=optin",
            "plan: scene=solid_quad shader_vs=g1_vs shader_fs=g1_solid_fs format=BGRA8Unorm target=64x64 pixels=4096 exact_required=1",
            "plan: scene=textured_quad shader_vs=g1_vs shader_fs=g1_textured_fs format=BGRA8Unorm target=64x64 pixels=4096 exact_required=1",
            "plan: scene=rounded_rect_clip shader_vs=g1_vs shader_fs=g1_rounded_fs format=BGRA8Unorm target=64x64 pixels=4096 g1b_fallback=radv exact_required=1",
        ]
    ) + "\n"


def _dry_run_g2_fixture() -> str:
    return "\n".join(
        [
            "native_render_g2_probe: DRY-RUN (0 IOKit calls, 0 GPU submissions)",
            "  DRY-RUN [3d-indexed-triangle-color] PASS ib=576dw pkts=162 idx_draws=1 pixels=65536 exact=65536",
            "  DRY-RUN [3d-depth-occlusion       ] PASS ib=624dw pkts=176 draws=2 pixels=65536 exact=65536 depth_write=OK",
            "  DRY-RUN [3d-mrt2-dual-color       ] PASS ib=640dw pkts=180 draws=1 MRT2 pixels=65536 exact=65536",
            "  DRY-RUN [3d-fallback-rejection    ] PASS fail-closed: MSAA4x=0dw(mask=0x4) SPI_PS_INPUT_ENA=0x0F00=0dw",
            "native_render_g2_probe: DRY-RUN PASS (4/4 scenes, 0 IOKit calls, 0 GPU submissions)",
            "metal_native_render_g2_probe: MODE=dry-run gpu_calls=0 state=skipped",
            "plan: scene=vbo_triangle target=64x64 pixels=4096",
            "plan: scene=indexed_quad_u16 target=64x64 pixels=4096",
            "plan: scene=indexed_quad_u32 target=64x64 pixels=4096",
            "plan: scene=depth_d32f_overlap target=64x64 pixels=4096",
            "plan: scene=stencil_mrt target=64x64 pixels=4096",
            "plan: scene=failclosed_d16_depth target=64x64 pixels=4096",
        ]
    ) + "\n"


def _dry_run_tess_gate_fixture() -> str:
    return "\n".join(
        [
            "# Tessellation Safety Gate (Post-PR #128, synthetic offline fixture, 0 GPU submissions)",
            "test_nmplugin_tess_synth: PASS (84 checks, 0 failures)",
            "spirv-val: PASS",
            "offline_wiring_tests=5/5",
            "defects_verified=tcs_nan_neg_outer_gate,patch_id_factor_indexing,patch_draw_range_bounds,instance_count_zero,nan_safe_max_tess_factor",
            "staged_bundle_verified=true",
            "trust_list_verified=true",
            "rollback_verified=true",
            "live_executed=false",
            "hang_kills_delta=0",
            "fault_deltas_clean=true",
            "RESULT: PASS",
        ]
    ) + "\n"


def build_dry_run_snapshot(release: str = "v0.8.0-dry-run") -> BenchmarkSnapshot:
    """Build a fully synthetic Wave 4-6 snapshot without touching any GPU or system state."""
    g1_results = parse_g1_report_text(_dry_run_g1_fixture())
    g1_results = [dataclasses.replace(r, dry_run=True) for r in g1_results]
    g1_metal_results = parse_g1_metal_report_text(_dry_run_g1_metal_fixture())
    g2_results = parse_g2_report_text(_dry_run_g2_fixture())
    tess_gate = parse_tess_gate_report_text(_dry_run_tess_gate_fixture())
    blit_suite = parse_blit_report_text(_dry_run_blit_fixture())
    air_nir = parse_air_nir_report_text(_dry_run_air_nir_fixture())
    vcn_entries, _ = parse_vcn_report_text(_dry_run_vcn_fixture())
    sensors = parse_sensors_text(_dry_run_sensors_fixture())

    backends: list[BackendBenchEntry] = [
        BackendBenchEntry(
            workload="compute_dispatch",
            backend="radv",
            category="compute",
            latency_ms=0.950,
            bit_exact=True,
            status="PASS",
            notes="dry-run synthetic RADV baseline",
        ),
        BackendBenchEntry(
            workload="compute_dispatch",
            backend="native_compute_spirv",
            category="compute",
            latency_ms=0.645,
            bit_exact=True,
            status="PASS",
            notes="dry-run synthetic native SPIR-V",
        ),
        BackendBenchEntry(
            workload="compute_dispatch",
            backend="native_compute_air_nir",
            category="compute",
            latency_ms=0.610,
            bit_exact=True,
            status="PASS",
            notes="dry-run synthetic AIR->NIR",
        ),
        BackendBenchEntry(
            workload="compute_dispatch",
            backend="native_compute_air_nir_tex",
            category="compute",
            latency_ms=0.602,
            bit_exact=True,
            status="PASS",
            notes="dry-run synthetic AIR->NIR opt-in 2D tex",
        ),
    ]
    for k in air_nir.tex_probe:
        if k.radv_ms is not None:
            backends.append(
                BackendBenchEntry(
                    workload=k.kernel,
                    backend="radv",
                    category="compute",
                    latency_ms=k.radv_ms,
                    bit_exact=k.bit_exact,
                    status=bool_to_status(k.bit_exact),
                    notes="dry-run synthetic " + k.kernel,
                )
            )
        if k.native_ms is not None:
            backends.append(
                BackendBenchEntry(
                    workload=k.kernel,
                    backend="native_compute_air_nir_tex",
                    category="compute",
                    latency_ms=k.native_ms,
                    bit_exact=k.bit_exact,
                    status=bool_to_status(k.bit_exact),
                    notes="dry-run synthetic " + k.kernel,
                )
            )
    if blit_suite.radv_latency_ms is not None:
        backends.append(
            BackendBenchEntry(
                workload="metal_blit_e2e",
                backend="radv",
                category="blit",
                latency_ms=blit_suite.radv_latency_ms,
                bit_exact=True,
                status="PASS",
                notes="dry-run synthetic P3B blit RADV baseline",
            )
        )
    if blit_suite.native_latency_ms is not None:
        backends.append(
            BackendBenchEntry(
                workload="metal_blit_e2e",
                backend="native_blit",
                category="blit",
                latency_ms=blit_suite.native_latency_ms,
                throughput=blit_suite.throughput_mib_s,
                throughput_unit="MiB/s",
                bit_exact=blit_suite.all_pass,
                status=blit_suite.status,
                notes="dry-run synthetic P3B native blit 7/7",
            )
        )

    g1_radv_baseline = {
        "ws-desktop-bg-window": 0.420,
        "ws-three-layer-stack": 0.610,
        "ws-rounded-window-clip": 0.380,
    }
    for g in summarize_g1_runs(g1_results):
        if g.gpu_ms_median is None:
            continue
        base = g1_radv_baseline.get(g.scene)
        if base is not None:
            backends.append(
                BackendBenchEntry(
                    workload=g.scene,
                    backend="radv",
                    category="render",
                    latency_ms=base,
                    bit_exact=True,
                    status="PASS",
                    notes="dry-run synthetic G1 RADV baseline",
                )
            )
        backends.append(
            BackendBenchEntry(
                workload=g.scene,
                backend="native_render_g1",
                category="render",
                latency_ms=g.gpu_ms_median,
                bit_exact=(g.status == "PASS" and g.pad_corruptions in (None, 0)),
                status=g.status,
                notes="dry-run synthetic Native Render G1",
            )
        )

    desktop = DesktopSmoothnessMetrics(
        refresh_hz=120.0,
        p50_frame_ms=2.10,
        p95_frame_ms=3.40,
        p99_frame_ms=4.90,
        zc_hit_rate_pct=100.0,
        zc_flips=360,
        zc_fallbacks=0,
        vbl_late_avg_us=120.0,
        windowserver_pid_stable=True,
        fault_deltas={k: 0 for k in FAULT_SYSCTLS},
    )

    return BenchmarkSnapshot(
        release=release,
        source_format="benchmark-snapshot",
        source_label="dry-run-synthetic",
        timestamp_utc="2026-01-01T00:00:00Z",
        git_commit="",
        hardware="Radeon 780M (gfx1103)",
        macos_version="26.7.2",
        kext_build=EXPECTED_KEXT_BUILD,
        wave32_interlock=True,
        backends=tuple(backends),
        media=tuple(vcn_entries),
        desktop=desktop,
        notes="Dry-run synthetic Wave 4-6 fixture (0 GPU/Metal/Vulkan/VCN submissions)",
        g1_scenes=tuple(g1_results),
        g1_metal_scenes=tuple(g1_metal_results),
        g2_scenes=tuple(g2_results),
        tess_gate=tess_gate,
        blit_suite=blit_suite,
        air_nir=air_nir,
        sensors=sensors,
        mode="dry-run",
    )


def apply_report_overlays(
    snap: BenchmarkSnapshot,
    *,
    g1_reports: Sequence[str | pathlib.Path] = (),
    g1_metal_report: str | pathlib.Path | None = None,
    g2_reports: Sequence[str | pathlib.Path] = (),
    tess_gate_report: str | pathlib.Path | None = None,
    blit_report: str | pathlib.Path | None = None,
    air_nir_report: str | pathlib.Path | None = None,
    vcn_report: str | pathlib.Path | None = None,
    sensors_report: str | pathlib.Path | None = None,
) -> BenchmarkSnapshot:
    """Overlay imported subsystem reports (G1/G1-Metal/G2/Tess/Blit/AIR-NIR/VCN/Sensors) onto a snapshot."""
    g1_scenes = snap.g1_scenes
    if g1_reports:
        imported: list[RenderG1SceneResult] = []
        for path in g1_reports:
            imported.extend(parse_g1_report_file(path))
        if imported:
            imported.sort(
                key=lambda r: (G1_SCENES.index(r.scene) if r.scene in G1_SCENES else 99, r.scene, r.run)
            )
            g1_scenes = tuple(imported)

    g1_metal_scenes = snap.g1_metal_scenes
    if g1_metal_report:
        imported_g1m = parse_g1_metal_report_file(g1_metal_report)
        if imported_g1m:
            g1_metal_scenes = tuple(imported_g1m)

    g2_scenes = snap.g2_scenes
    if g2_reports:
        imported_g2: list[RenderG2SceneResult] = []
        for path in g2_reports:
            imported_g2.extend(parse_g2_report_file(path))
        if imported_g2:
            g2_scenes = tuple(imported_g2)

    tess_gate = snap.tess_gate
    if tess_gate_report:
        tess_gate = parse_tess_gate_report_file(tess_gate_report)

    blit_suite = snap.blit_suite
    if blit_report:
        blit_suite = parse_blit_report_file(blit_report)

    air_nir = snap.air_nir
    if air_nir_report:
        air_nir = parse_air_nir_report_file(air_nir_report)

    media = list(snap.media)
    if vcn_report:
        entries, _meta = parse_vcn_report_file(vcn_report)
        if entries:
            replaced_workloads = {e.workload for e in entries}
            media = [m for m in media if m.workload not in replaced_workloads]
            media.extend(entries)

    sensors = snap.sensors
    if sensors_report:
        sensors = parse_sensors_report_file(sensors_report)

    return dataclasses.replace(
        snap,
        g1_scenes=g1_scenes,
        g1_metal_scenes=g1_metal_scenes,
        g2_scenes=g2_scenes,
        tess_gate=tess_gate,
        blit_suite=blit_suite,
        air_nir=air_nir,
        media=tuple(media),
        sensors=sensors,
    )


class LiveGuardError(RuntimeError):
    """Raised when a live benchmark run trips the 7-fault sysctl or WindowServer guard."""


def _read_sysctl_int(name: str) -> int | None:
    try:
        proc = subprocess.run(["sysctl", "-n", name], capture_output=True, text=True, timeout=5)
    except (OSError, subprocess.SubprocessError):
        return None
    if proc.returncode != 0:
        return None
    val = proc.stdout.strip()
    if not re.fullmatch(r"-?\d+", val):
        return None
    return int(val)


def _windowserver_pid() -> str | None:
    try:
        proc = subprocess.run(["pgrep", "-x", "WindowServer"], capture_output=True, text=True, timeout=5)
    except (OSError, subprocess.SubprocessError):
        return None
    if proc.returncode != 0:
        return None
    pids = [p.strip() for p in proc.stdout.splitlines() if p.strip()]
    return pids[0] if pids else None


def _guard_snapshot() -> tuple[dict[str, int | None], str | None]:
    counters = {name: _read_sysctl_int(name) for name in FAULT_SYSCTLS}
    return counters, _windowserver_pid()


def check_7_fault_guard(
    before: Mapping[str, int | None],
    after: Mapping[str, int | None],
    ws_before: str | None,
    ws_after: str | None,
) -> list[str]:
    """Pure 7-fault + WindowServer PID guard comparator. Returns violation strings."""
    violations: list[str] = []
    for key in FAULT_SYSCTLS:
        b = before.get(key)
        a = after.get(key)
        if b is None or a is None:
            violations.append(f"{key}: unreadable ({b} -> {a})")
        elif a != b:
            violations.append(f"{key}: changed {b} -> {a}")
    if not ws_before or not ws_after or str(ws_before) != str(ws_after):
        violations.append(f"WindowServer PID changed: {ws_before} -> {ws_after}")
    return violations


def evaluate_7_fault_deltas(
    before: Mapping[str, int | None],
    after: Mapping[str, int | None],
    ws_before: str | int | None,
    ws_after: str | int | None,
) -> dict[str, Any]:
    """Structured pre/post 7-fault guard delta assertion helper (100% offline-testable)."""
    ws_b = str(ws_before) if ws_before is not None and str(ws_before) != "" else None
    ws_a = str(ws_after) if ws_after is not None and str(ws_after) != "" else None
    violations = check_7_fault_guard(before, after, ws_b, ws_a)
    deltas: dict[str, int | None] = {}
    for key in FAULT_SYSCTLS:
        b = before.get(key)
        a = after.get(key)
        deltas[key] = (a - b) if (isinstance(a, int) and isinstance(b, int)) else None
    ws_stable = bool(ws_b and ws_a and ws_b == ws_a)
    return {
        "passed": len(violations) == 0,
        "deltas": deltas,
        "violations": violations,
        "windowserver_pid_stable": ws_stable,
        "checked_sysctls": list(FAULT_SYSCTLS),
    }


def _require_executable(path: str | pathlib.Path, flag: str) -> str:
    p = pathlib.Path(path)
    if not p.is_file() or not os.access(p, os.X_OK):
        raise ValueError(f"{flag} path is not an executable file: {p.name}")
    return str(p)


def _run_live_command(
    cmd: Sequence[str],
    *,
    env_extra: Mapping[str, str] | None = None,
    timeout: int = 180,
) -> str:
    env = os.environ.copy()
    if env_extra:
        env.update(env_extra)
    proc = subprocess.run(list(cmd), env=env, capture_output=True, text=True, timeout=timeout)
    if proc.returncode != 0:
        tail_lines = (proc.stderr or proc.stdout or "").strip().splitlines()[-3:]
        raise ValueError(f"live probe exited rc={proc.returncode}: {' | '.join(tail_lines)}")
    return proc.stdout + ("\n" + proc.stderr if proc.stderr else "")


def _extract_vecadd_median(text: str) -> float | None:
    return _re_first_float(r"\bvecadd_f32\s*:\s*\d+\s+submissions,\s*median\s+([0-9]+(?:\.[0-9]+)?)\s*ms", text)


def _backends_from_reports(
    g1_results: Sequence[RenderG1SceneResult],
    blit_suite: BlitSuiteReport | None,
    air_nir: AirNirReport | None,
) -> list[BackendBenchEntry]:
    backends: list[BackendBenchEntry] = []
    if air_nir is not None:
        if air_nir.radv_compute_ms is not None:
            backends.append(
                BackendBenchEntry("compute_dispatch", "radv", "compute", latency_ms=air_nir.radv_compute_ms, bit_exact=True, status="PASS", notes="live air_nir RADV")
            )
        if air_nir.native_compute_ms is not None:
            backends.append(
                BackendBenchEntry("compute_dispatch", "native_compute_spirv", "compute", latency_ms=air_nir.native_compute_ms, bit_exact=True, status="PASS", notes="live air_nir native")
            )
        if air_nir.native_air_nir_ms is not None:
            backends.append(
                BackendBenchEntry("compute_dispatch", "native_compute_air_nir", "compute", latency_ms=air_nir.native_air_nir_ms, bit_exact=True, status="PASS", notes="live air_nir AIR->NIR")
            )
        for k in air_nir.tex_probe:
            if k.radv_ms is not None:
                backends.append(
                    BackendBenchEntry(k.kernel, "radv", "compute", latency_ms=k.radv_ms, bit_exact=k.bit_exact, status=bool_to_status(k.bit_exact), notes="metal_air_tex_probe")
                )
            if k.native_ms is not None:
                backends.append(
                    BackendBenchEntry(k.kernel, "native_compute_air_nir_tex", "compute", latency_ms=k.native_ms, bit_exact=k.bit_exact, status=bool_to_status(k.bit_exact), notes="metal_air_tex_probe")
                )
    if blit_suite is not None:
        if blit_suite.radv_latency_ms is not None:
            backends.append(
                BackendBenchEntry("metal_blit_e2e", "radv", "blit", latency_ms=blit_suite.radv_latency_ms, bit_exact=True, status="PASS", notes="P3B blit RADV baseline")
            )
        if blit_suite.native_latency_ms is not None:
            backends.append(
                BackendBenchEntry(
                    "metal_blit_e2e",
                    "native_blit",
                    "blit",
                    latency_ms=blit_suite.native_latency_ms,
                    throughput=blit_suite.throughput_mib_s,
                    throughput_unit="MiB/s",
                    bit_exact=blit_suite.all_pass,
                    status=blit_suite.status,
                    notes="P3B native blit 7/7",
                )
            )
    for g in summarize_g1_runs(g1_results):
        if g.gpu_ms_median is not None:
            backends.append(
                BackendBenchEntry(
                    g.scene,
                    "native_render_g1",
                    "render",
                    latency_ms=g.gpu_ms_median,
                    bit_exact=(g.status == "PASS" and g.pad_corruptions in (None, 0)),
                    status=g.status,
                    notes="Native Render G1",
                )
            )
    return backends


def collect_live_snapshot(args: argparse.Namespace) -> BenchmarkSnapshot:
    """Collect a Wave32-interlocked live snapshot with a fail-closed 7-fault guard.

    This function is never invoked by ``--dry-run`` or offline unit tests. It requires
    explicit ``--i-understand-live-gpu`` acknowledgement and aborts before any probe if
    the Wave32 interlock or 7-fault baseline is not clean.
    """
    if not getattr(args, "i_understand_live_gpu", False):
        raise ValueError("--live requires --i-understand-live-gpu acknowledgement (fail-closed)")

    pt = os.environ.get("RADV_PERFTEST", "")
    ws = os.environ.get("NVMTL_COMPUTE_WAVE_SIZE", "")
    if f",{WAVE32_RADV_PERFTEST_TOKEN}," not in f",{pt},":
        raise ValueError(f"RADV_PERFTEST must contain {WAVE32_RADV_PERFTEST_TOKEN} (Wave32 interlock)")
    if ws != "32":
        raise ValueError("NVMTL_COMPUTE_WAVE_SIZE must be 32 (Wave32 interlock)")

    before, ws0 = _guard_snapshot()
    bad_before = [f"{k}={v}" for k, v in before.items() if v is None or v != 0]
    if ws0 is None:
        bad_before.append("WindowServer PID unreadable")
    if bad_before:
        raise LiveGuardError("pre-run guard not clean: " + ", ".join(bad_before))

    def _gate(stage: str) -> dict[str, int | None]:
        after, ws1 = _guard_snapshot()
        violations = check_7_fault_guard(before, after, ws0, ws1)
        if violations:
            raise LiveGuardError(f"{stage}: " + "; ".join(violations))
        return after

    timeout = int(getattr(args, "probe_timeout", 180) or 180)
    g1_results: list[RenderG1SceneResult] = []
    blit_suite: BlitSuiteReport | None = None
    air_nir: AirNirReport | None = None
    vcn_entries: list[MediaBenchEntry] = []
    notes_parts: list[str] = []
    backends: list[BackendBenchEntry] = []

    if getattr(args, "g1_probe", None):
        probe = _require_executable(args.g1_probe, "--g1-probe")
        runs = max(1, int(getattr(args, "g1_runs", G1_DEFAULT_RUNS) or G1_DEFAULT_RUNS))
        for run_idx in range(1, runs + 1):
            text = _run_live_command(
                [probe, "--live", "--i-understand-live-gpu", "--suite"], timeout=timeout
            )
            _gate(f"g1 run {run_idx}")
            parsed = parse_g1_report_text(text)
            g1_results.extend(dataclasses.replace(r, run=run_idx) for r in parsed)
        g1_results.sort(
            key=lambda r: (G1_SCENES.index(r.scene) if r.scene in G1_SCENES else 99, r.scene, r.run)
        )

    if getattr(args, "blit_probe", None):
        probe = _require_executable(args.blit_probe, "--blit-probe")
        text = _run_live_command(
            [probe, "--require-native"],
            env_extra={"NVMTL_BLIT_BACKEND": "native", "NVMTL_COMPUTE_BACKEND": "native"},
            timeout=timeout,
        )
        _gate("blit p3b e2e")
        blit_suite = parse_blit_report_text(text)

    if getattr(args, "air_nir_probe", None):
        probe = _require_executable(args.air_nir_probe, "--air-nir-probe")
        radv_txt = _run_live_command(
            [probe],
            env_extra={"NVMTL_COMPUTE_BACKEND": "radv", "NVMTL_AIR_COMPILER": "spirv"},
            timeout=timeout,
        )
        _gate("air_nir radv baseline")
        native_txt = _run_live_command(
            [probe],
            env_extra={"NVMTL_COMPUTE_BACKEND": "native", "NVMTL_AIR_COMPILER": "spirv"},
            timeout=timeout,
        )
        _gate("air_nir native")
        air_txt = _run_live_command(
            [probe],
            env_extra={
                "NVMTL_COMPUTE_BACKEND": "native",
                "NVMTL_AIR_COMPILER": "nir",
                "NVMTL_AIR_COMPILER_TEX": "1",
            },
            timeout=timeout,
        )
        _gate("air_nir tex opt-in")
        base_report = parse_air_nir_report_text(air_txt)
        compile_failures = base_report.compile_failures
        if compile_failures is None and base_report.status == "PASS":
            compile_failures = 0
        air_nir = dataclasses.replace(
            base_report,
            radv_compute_ms=_extract_vecadd_median(radv_txt) or base_report.radv_compute_ms,
            native_compute_ms=_extract_vecadd_median(native_txt) or base_report.native_compute_ms,
            native_air_nir_ms=_extract_vecadd_median(air_txt) or base_report.native_air_nir_ms,
            compile_failures=compile_failures,
            pure_buffer_covered=base_report.pure_buffer_covered or AIR_NIR_REFERENCE["pure_buffer_covered"],
            pure_buffer_total=base_report.pure_buffer_total or AIR_NIR_REFERENCE["pure_buffer_total"],
            pure_buffer_overall_covered=base_report.pure_buffer_overall_covered or AIR_NIR_REFERENCE["pure_buffer_overall_covered"],
            pure_buffer_overall_total=base_report.pure_buffer_overall_total or AIR_NIR_REFERENCE["pure_buffer_overall_total"],
            tex_opt_in_enabled=True,
            tex_covered=base_report.tex_covered or AIR_NIR_REFERENCE["tex_covered"],
            tex_total=base_report.tex_total or AIR_NIR_REFERENCE["tex_total"],
            notes="live air_nir probe; coverage reference from Phase 10 (894/900 PB, 541/744 tex)",
        )

    if getattr(args, "metal_air_tex_probe", None):
        probe = _require_executable(args.metal_air_tex_probe, "--metal-air-tex-probe")
        text = _run_live_command(
            [probe],
            env_extra={"NVMTL_AIR_COMPILER": "nir", "NVMTL_AIR_COMPILER_TEX": "1"},
            timeout=timeout,
        )
        _gate("metal_air_tex_probe")
        probe_report = parse_air_nir_report_text(text)
        if probe_report.tex_probe:
            if air_nir is None:
                air_nir = probe_report
            else:
                air_nir = dataclasses.replace(air_nir, tex_probe=probe_report.tex_probe)

    if getattr(args, "vcn_probe", None):
        probe = _require_executable(args.vcn_probe, "--vcn-probe")
        gpuvm = _read_sysctl_int("debug.phx_vcn_gpuvm")
        if gpuvm != 1:
            notes_parts.append("vcn4k skipped: debug.phx_vcn_gpuvm != 1 (boot-arg/sysctl not enabled)")
        else:
            fixtures = [
                ("H264 4K", os.environ.get("NULLARC_VCN_4K_H264", "")),
                ("HEVC 8-bit 4K", os.environ.get("NULLARC_VCN_4K_HEVC8", "")),
                ("HEVC Main10 4K", os.environ.get("NULLARC_VCN_4K_HEVC10", "")),
                ("AV1 1080p", os.environ.get("NULLARC_VCN_AV1_1080P", "")),
            ]
            fixtures = [(lbl, p) for lbl, p in fixtures if p]
            if not fixtures:
                notes_parts.append("vcn4k skipped: no 4K fixtures configured via NULLARC_VCN_* env")
            for label, path in fixtures:
                dec0 = _read_sysctl_int("debug.phx_vcn_decodes")
                err0 = _read_sysctl_int("debug.phx_vcn_errors")
                rst0 = _read_sysctl_int("debug.phx_vcn_resets")
                text = _run_live_command(
                    [probe, "--live", "--no-build", "--expect-pool-mib", "128", "--input", path],
                    timeout=timeout,
                )
                _gate(f"vcn {label}")
                dec1 = _read_sysctl_int("debug.phx_vcn_decodes")
                err1 = _read_sysctl_int("debug.phx_vcn_errors")
                rst1 = _read_sysctl_int("debug.phx_vcn_resets")
                parsed_entries, meta = parse_vcn_report_text(text)
                bo_drain = _to_int(meta.get("bo_drain"))
                err_delta = (err1 - err0) if (err1 is not None and err0 is not None) else _to_int(meta.get("errors_delta"))
                rst_delta = (rst1 - rst0) if (rst1 is not None and rst0 is not None) else _to_int(meta.get("resets_delta"))
                dec_delta = (dec1 - dec0) if (dec1 is not None and dec0 is not None) else _to_int(meta.get("decodes_delta"))
                if parsed_entries:
                    for e in parsed_entries:
                        vcn_entries.append(
                            dataclasses.replace(
                                e,
                                vcn_decodes_delta=e.vcn_decodes_delta if e.vcn_decodes_delta is not None else dec_delta,
                                vcn_errors_delta=err_delta,
                                vcn_resets_delta=rst_delta,
                                bo_drain=bo_drain if bo_drain is not None else e.bo_drain,
                                gpuvm_enabled=True,
                            )
                        )
                else:
                    vcn_entries.append(
                        MediaBenchEntry(
                            workload=_vcn_workload_slug(label, "4K" if "4K" in label else "1080p"),
                            codec=label.rsplit(" ", 1)[0],
                            resolution="4K" if "4K" in label else "1080p",
                            vcn_decodes_delta=dec_delta,
                            gpuvm_enabled=True,
                            vcn_errors_delta=err_delta,
                            vcn_resets_delta=rst_delta,
                            bo_drain=bo_drain,
                            status="PASS" if (not err_delta and not rst_delta and not bo_drain) else "FAIL",
                            notes=f"live vcn {label}",
                        )
                    )

    # Sensor telemetry: SMCPhxSensor TG0D/PCPG sysctls + IOAccelerator + PhxBringup.
    sensor_lines: list[str] = []
    for sysctl_name in (
        "debug.phx_smc_gpu_temp_mc",
        "debug.phx_smc_gpu_mw",
        "debug.phx_pm_gfxclk",
        "debug.phx_pm_busy",
        "debug.phx_pm_apu_mw",
        "debug.phx_pm_gfx_temp",
        "debug.phx_vram_used_bytes",
        "debug.nmtrust_passed",
    ):
        val = _read_sysctl_int(sysctl_name)
        if val is not None:
            sensor_lines.append(f"{sysctl_name}={val}")
    try:
        ioreg = subprocess.run(["ioreg", "-r", "-c", "IOAccelerator", "-l"], capture_output=True, text=True, timeout=10)
        if ioreg.returncode == 0 and ioreg.stdout:
            sensor_lines.append(ioreg.stdout)
    except (OSError, subprocess.SubprocessError):
        pass
    sensors = parse_sensors_text("\n".join(sensor_lines), source_label="live") if sensor_lines else None

    after_final = _gate("final")
    backends = _backends_from_reports(g1_results, blit_suite, air_nir)

    fault_deltas = {
        k: ((after_final.get(k) - before[k]) if (after_final.get(k) is not None and before.get(k) is not None) else None)
        for k in FAULT_SYSCTLS
    }
    desktop = DesktopSmoothnessMetrics(
        zc_flips=None,
        windowserver_pid_stable=True,
        fault_deltas=fault_deltas,
    )

    ts = _dt.datetime.now(tz=_dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    release = "live-run"
    rel_names = getattr(args, "release_name", []) or []
    if rel_names:
        if len(rel_names) > 1:
            raise ValueError("only one --release-name is allowed in --live mode")
        release = rel_names[0]
    notes = "live collection (Wave32 interlocked, 7-fault guarded)"
    if notes_parts:
        notes += "; " + "; ".join(notes_parts)

    return BenchmarkSnapshot(
        release=release,
        source_format="benchmark-snapshot",
        source_label="live-collection",
        timestamp_utc=ts,
        hardware="Radeon 780M (gfx1103)",
        kext_build=EXPECTED_KEXT_BUILD,
        wave32_interlock=True,
        backends=tuple(backends),
        media=tuple(vcn_entries),
        desktop=desktop,
        notes=notes,
        g1_scenes=tuple(g1_results),
        blit_suite=blit_suite,
        air_nir=air_nir,
        sensors=sensors,
        mode="live",
    )


# --------------------------------------------------------------------------- #
# CLI Entry Point
# --------------------------------------------------------------------------- #

def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="nullarc_bench_dashboard.py",
        description=(
            "NullArc Public Reproducible Performance & Stability Benchmark Dashboard "
            "(stdlib-only Python 3, 100% offline by default)."
        ),
    )
    parser.add_argument(
        "--inputs",
        nargs="+",
        default=[],
        help="One or more input JSON files (nullarc_compat_matrix, nullarc_bench, or benchmark snapshots). First input is baseline.",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Generate the Wave 4-6 dashboard from a synthetic offline fixture (0 GPU/Metal/Vulkan/VCN submissions).",
    )
    parser.add_argument(
        "--live",
        action="store_true",
        help="Opt-in live hardware collection. Requires --i-understand-live-gpu, Wave32 interlock, and a clean 7-fault baseline.",
    )
    parser.add_argument(
        "--i-understand-live-gpu",
        action="store_true",
        help="Explicit acknowledgement required by --live before any GPU/VCN probe executes.",
    )
    parser.add_argument(
        "--g1-report",
        action="append",
        default=[],
        metavar="PATH",
        help="Import Native Render G1 report (G1-LIVE-REPORT-V*.txt or JSON; repeatable).",
    )
    parser.add_argument(
        "--g1-metal-report",
        default=None,
        metavar="PATH",
        help="Import Native Render G1 Metal opt-in API probe report (metal_native_render_g1_probe text or JSON).",
    )
    parser.add_argument(
        "--g2-report",
        action="append",
        default=[],
        metavar="PATH",
        help="Import Native Render G2 3D probe report (native_render_g2_probe or metal_native_render_g2_probe text/JSON; repeatable).",
    )
    parser.add_argument(
        "--tess-gate-report",
        default=None,
        metavar="PATH",
        help="Import post-PR #128 tessellation safety regression gate report (text or JSON).",
    )
    parser.add_argument("--blit-report", default=None, metavar="PATH", help="Import P3B native blit suite report (text or JSON).")
    parser.add_argument("--air-nir-report", default=None, metavar="PATH", help="Import Stage 3 AIR->NIR + 2D texture report (text or JSON).")
    parser.add_argument("--vcn-report", default=None, metavar="PATH", help="Import VCN 4K GPUVM / AV1 report (text or JSON).")
    parser.add_argument("--sensors-report", default=None, metavar="PATH", help="Import GPU sensor telemetry report (SMC TG0D/PCPG + IOAccelerator text/JSON).")
    parser.add_argument("--g1-probe", default=None, metavar="PATH", help="User-supplied native_render_g1_probe binary path for --live.")
    parser.add_argument("--blit-probe", default=None, metavar="PATH", help="User-supplied native_blit_metal_e2e binary path for --live.")
    parser.add_argument("--air-nir-probe", default=None, metavar="PATH", help="User-supplied native_compute_metal_e2e binary path for --live.")
    parser.add_argument("--metal-air-tex-probe", default=None, metavar="PATH", help="Optional user-supplied metal_air_tex_probe binary path for --live.")
    parser.add_argument("--vcn-probe", default=None, metavar="PATH", help="User-supplied VCN probe script/binary path for --live.")
    parser.add_argument("--g1-runs", type=int, default=G1_DEFAULT_RUNS, help="Repeatability runs for --live G1 probe (default: 3).")
    parser.add_argument("--probe-timeout", type=int, default=180, help="Per-probe timeout in seconds for --live (default: 180).")
    parser.add_argument(
        "--release-name",
        action="append",
        default=[],
        help="Optional release label override per input (repeatable, must match --inputs count).",
    )
    parser.add_argument(
        "--out-md",
        default=None,
        help="Write sanitized GitHub-flavored Markdown report to this path.",
    )
    parser.add_argument(
        "--out-html",
        default=None,
        help="Write sanitized self-contained offline HTML + inline SVG dashboard to this path.",
    )
    parser.add_argument(
        "--out-json",
        default=None,
        help="Write sanitized aggregated dashboard JSON to this path.",
    )
    parser.add_argument(
        "--fail-on-regression",
        type=float,
        default=None,
        metavar="PCT",
        help="Exit non-zero if latency/P99 regresses or FPS drops more than PCT%% vs first input, or if any fault counter drifts.",
    )
    parser.add_argument(
        "--redact-user",
        action="append",
        default=[],
        help="Additional username token to redact from outputs (repeatable).",
    )
    parser.add_argument(
        "--redact-host",
        action="append",
        default=[],
        help="Additional hostname token to redact from outputs (repeatable).",
    )
    parser.add_argument(
        "--redact-serial",
        action="append",
        default=[],
        help="Additional serial token to redact from outputs (repeatable).",
    )
    parser.add_argument(
        "--quiet",
        action="store_true",
        help="Suppress Markdown summary on stdout when output files are written.",
    )
    return parser


def _overlay_args(args: argparse.Namespace, snap: BenchmarkSnapshot) -> BenchmarkSnapshot:
    return apply_report_overlays(
        snap,
        g1_reports=args.g1_report,
        g1_metal_report=args.g1_metal_report,
        g2_reports=args.g2_report,
        tess_gate_report=args.tess_gate_report,
        blit_report=args.blit_report,
        air_nir_report=args.air_nir_report,
        vcn_report=args.vcn_report,
        sensors_report=args.sensors_report,
    )


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    try:
        if args.live and args.dry_run:
            raise ValueError("--live and --dry-run are mutually exclusive")
        if args.g1_runs < 1:
            raise ValueError("--g1-runs must be >= 1")

        if args.live:
            snap = collect_live_snapshot(args)
            snap = _overlay_args(args, snap)
            snapshots = [snap]
        elif args.dry_run:
            if args.inputs:
                raise ValueError("--dry-run cannot be combined with --inputs")
            if len(args.release_name) > 1:
                raise ValueError("only one --release-name is allowed with --dry-run")
            release = args.release_name[0] if args.release_name else "v0.8.0-dry-run"
            snap = build_dry_run_snapshot(release=release)
            snap = _overlay_args(args, snap)
            snapshots = [snap]
        elif not args.inputs and any(
            (
                args.g1_report,
                args.g1_metal_report,
                args.g2_report,
                args.tess_gate_report,
                args.blit_report,
                args.air_nir_report,
                args.vcn_report,
                args.sensors_report,
            )
        ):
            if len(args.release_name) > 1:
                raise ValueError("only one --release-name is allowed with report imports")
            release = args.release_name[0] if args.release_name else "v0.8.0-imported-reports"
            snap = build_dry_run_snapshot(release=release)
            snap = _overlay_args(args, snap)
            snapshots = [snap]
        else:
            if not args.inputs:
                raise ValueError("either --inputs, --dry-run, --live, or subsystem report flags are required")
            if args.release_name and len(args.release_name) != len(args.inputs):
                raise ValueError("--release-name count must match --inputs count when specified")
            snapshots = []
            for idx, path in enumerate(args.inputs):
                override = args.release_name[idx] if args.release_name else None
                snapshots.append(load_snapshot_file(path, release_override=override))
            if any(
                (
                    args.g1_report,
                    args.g1_metal_report,
                    args.g2_report,
                    args.tess_gate_report,
                    args.blit_report,
                    args.air_nir_report,
                    args.vcn_report,
                    args.sensors_report,
                )
            ):
                snapshots[-1] = _overlay_args(args, snapshots[-1])

        report, md_text, _html_text, _json_text = _generate_from_snapshots(
            snapshots,
            fail_on_regression_pct=args.fail_on_regression,
            out_md=args.out_md,
            out_html=args.out_html,
            out_json=args.out_json,
            extra_usernames=args.redact_user,
            extra_hostnames=args.redact_host,
            extra_serials=args.redact_serial,
        )
    except LiveGuardError as exc:
        sys.stderr.write(f"nullarc_bench_dashboard: LIVE GUARD ABORT: {exc}\n")
        return 3
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        sys.stderr.write(f"nullarc_bench_dashboard: ERROR: {exc}\n")
        return 2

    if not args.quiet:
        sys.stdout.write(md_text)

    if not report.passed:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
