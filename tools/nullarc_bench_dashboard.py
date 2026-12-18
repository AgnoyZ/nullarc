#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""NullArc Public Reproducible Performance & Stability Benchmark Dashboard.

Stdlib-only Python 3 benchmark aggregator and offline report generator for
NullArc on macOS RDNA 3 (gfx1103 / Radeon 780M).

Consumes one or more JSON result files from:
  - ``tools/nullarc_compat_matrix.py`` (schema ``nullarc-compat-matrix/1``)
  - ``tools/bench/nullarc_bench.sh`` (``tool == "nullarc_bench"``)
  - Standardized benchmark snapshots (schema ``nullarc-bench-snapshot/1``)

Compares across releases and backends:
  - Compute / Blit / Render backends:
      * RADV (baseline)
      * Native Compute (SPIR-V)
      * Native Compute (AIR->NIR->ACO)
      * Native Blit (MEC CP-DMA)
      * Native Render G0 / G0.5
    Metrics: speedup ratios vs RADV, median latency (ms), us/CB, bit/pixel exactness.
  - Media & Power (VCN 4.0.2):
      * 1080p / 4K HEVC Main10 / AV1 decode FPS, CPU% reduction, STAPM package watts,
        GFX / SoC / CPU temperatures (deg C).
  - Desktop Smoothness (120 Hz WindowServer):
      * P50 / P95 / P99 frame times (ms), zero-copy hit rate (%), 7 fault sysctl drift
        (hard-flags any non-zero fault drift or WindowServer PID change in red).
  - Release-over-Release Regression Gate (``--fail-on-regression <pct>``):
      * Exits non-zero if latency regresses past ``<pct>%``, FPS drops past ``<pct>%``,
        any fault counter increments (> 0 or negative reset), or WindowServer PID drifts.

Outputs:
  - GitHub-flavored Markdown report with ASCII/Mermaid summary (``--out-md``)
  - Self-contained single-file offline HTML dashboard with inline SVG comparison charts
    (zero external CDN dependencies, dark/light theme friendly, ``--out-html``)
  - Optional normalized sanitized JSON bundle (``--out-json``)

Strict PII sanitization is applied before writing any output (strips usernames,
/Users/<name>, hostnames, SMBIOS/platform serials, UUIDs, MAC addresses, private IPv4s,
and email addresses). 100% offline: never touches live hardware, EFI, AuxKC, or kexts.
"""

from __future__ import annotations

import argparse
import dataclasses
import datetime as _dt
import html as _html
import json
import math
import pathlib
import re
import sys
from typing import Any, Mapping, Sequence

# --------------------------------------------------------------------------- #
# Constants & Canonical Schema
# --------------------------------------------------------------------------- #

SNAPSHOT_SCHEMA_VERSION = "nullarc-bench-snapshot/1"
COMPAT_MATRIX_SCHEMA = "nullarc-compat-matrix/1"
EXPECTED_KEXT_BUILD = 36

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
    "native_blit",
    "native_render_g0",
    "native_render_g05",
)

BACKEND_LABELS: dict[str, str] = {
    "radv": "RADV (Baseline)",
    "native_compute_spirv": "Native Compute (SPIR-V)",
    "native_compute_air_nir": "Native Compute (AIR->NIR->ACO)",
    "native_blit": "Native Blit (CP-DMA)",
    "native_render_g0": "Native Render G0",
    "native_render_g05": "Native Render G0.5",
}

BACKEND_COLORS: dict[str, str] = {
    "radv": "#64748b",
    "native_compute_spirv": "#2563eb",
    "native_compute_air_nir": "#10b981",
    "native_blit": "#8b5cf6",
    "native_render_g0": "#f59e0b",
    "native_render_g05": "#ec4899",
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
}

# Map compat-matrix case_ids to normalized (workload, backend) pairs.
_COMPAT_CASE_BACKEND_MAP: dict[str, tuple[str, str]] = {
    "compute_metal_e2e_radv": ("metal_compute_e2e", "radv"),
    "compute_metal_e2e_native": ("metal_compute_e2e", "native_compute_spirv"),
    "compute_metal_e2e_air_nir": ("metal_compute_e2e", "native_compute_air_nir"),
    "compute_mps_wave32_microbench": ("mps_wave32_microbench", "radv"),
    "compute_llama_cpp_metal": ("llama_cpp_metal", "radv"),
    "compute_mlx_metal_smoke": ("mlx_metal_smoke", "radv"),
    "render_native_g0_probe": ("offscreen_solid_quad", "native_render_g0"),
    "render_native_g05_probe": ("offscreen_textured_quad", "native_render_g05"),
    "blit_native_metal_e2e": ("metal_blit_e2e", "native_blit"),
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

    @property
    def computed_cpu_reduction_pct(self) -> float | None:
        if self.cpu_reduction_pct is not None:
            return self.cpu_reduction_pct
        if self.cpu_pct_sw is not None and self.cpu_pct_hw is not None and self.cpu_pct_sw > 0:
            return round(((self.cpu_pct_sw - self.cpu_pct_hw) / self.cpu_pct_sw) * 100.0, 2)
        return None

    def to_dict(self) -> dict[str, Any]:
        d = dataclasses.asdict(self)
        d["computed_cpu_reduction_pct"] = self.computed_cpu_reduction_pct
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
        }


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
                    bit_exact=(status == "PASS"),
                    status=status,
                    notes=str(c.get("title") or ""),
                )
            )
        elif suite == "video" or case_id.startswith("video_"):
            res = "4K" if "4k" in case_id.lower() else ("1080p" if "1080p" in case_id.lower() else "unknown")
            codec = "HEVC Main10" if "hevc" in case_id.lower() else ("AV1" if "av1" in case_id.lower() else "H.264/HEVC")
            stapm = _to_float(post.get("stapm_cur_mw_raw"))
            # SMU13 StapmCurrentLimit sysctl reports Watts despite _mw suffix.
            media.append(
                MediaBenchEntry(
                    workload=case_id,
                    codec=codec,
                    resolution=res,
                    decode_fps=_to_float(metrics.get("fps")),
                    cpu_pct_hw=_to_float(metrics.get("cpu_pct_hw")),
                    cpu_pct_sw=_to_float(metrics.get("cpu_pct_sw")),
                    cpu_reduction_pct=_to_float(metrics.get("cpu_reduction_pct")),
                    stapm_watts=stapm,
                    gfx_temp_c=_to_float(post.get("gfx_temp_c")),
                    soc_temp_c=_to_float(post.get("soc_temp_c")),
                    cpu_temp_c=_to_float(post.get("cpu_temp_c")),
                    vcn_decodes_delta=_to_int(wd.get("vcn_decodes_delta")),
                    bit_exact=(status == "PASS"),
                    status=status,
                    notes=str(c.get("title") or ""),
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
            )
        )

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
    )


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
        media.append(
            MediaBenchEntry(
                workload=str(item.get("workload") or item.get("name") or "vcn_decode"),
                codec=str(item.get("codec") or "HEVC Main10"),
                resolution=str(item.get("resolution") or "4K"),
                decode_fps=_to_float(item.get("decode_fps") if "decode_fps" in item else item.get("fps")),
                cpu_pct_hw=_to_float(item.get("cpu_pct_hw")),
                cpu_pct_sw=_to_float(item.get("cpu_pct_sw")),
                cpu_reduction_pct=_to_float(item.get("cpu_reduction_pct")),
                stapm_watts=_to_float(item.get("stapm_watts")),
                gfx_temp_c=_to_float(item.get("gfx_temp_c")),
                soc_temp_c=_to_float(item.get("soc_temp_c")),
                cpu_temp_c=_to_float(item.get("cpu_temp_c")),
                vcn_decodes_delta=_to_int(item.get("vcn_decodes_delta")),
                bit_exact=_to_bool(item.get("bit_exact")),
                status=str(item.get("status") or "PASS"),
                notes=str(item.get("notes") or ""),
            )
        )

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
    )


def ingest_json_payload(
    raw: Mapping[str, Any],
    *,
    source_label: str = "input",
    release_override: str | None = None,
) -> BenchmarkSnapshot:
    """Auto-detect input JSON schema and normalize into a BenchmarkSnapshot."""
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

    def to_dict(self) -> dict[str, Any]:
        return {
            "schema": self.schema,
            "generated_utc": self.generated_utc,
            "releases": list(self.releases),
            "snapshots": [s.to_dict() for s in self.snapshots],
            "backend_rows": [r.to_dict() for r in self.backend_rows],
            "media_rows": list(self.media_rows),
            "desktop_rows": list(self.desktop_rows),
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
            if b.bit_exact is False or b.status.upper() == "FAIL":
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

    passed = not any(r.severity == "FAIL" for r in regressions)
    ts = generated_utc or _dt.datetime.now(tz=_dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    return DashboardReport(
        schema=SNAPSHOT_SCHEMA_VERSION,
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

    # Section 2: Backend comparisons.
    lines.extend(["", "## 2. Compute / Blit / Render Backend Comparison", ""])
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

    # Section 3: Media & Power (VCN 4.0.2).
    lines.extend(["", "## 3. Media & Power (VCN 4.0.2)", ""])
    if report.media_rows:
        lines.extend(
            [
                "| Release | Workload | Codec | Res | Decode FPS | CPU% (HW / SW) | CPU Reduction | STAPM (W) | GFX / SoC / CPU (C) | Status |",
                "|---|---|---|---|---:|---|---:|---:|---|---|",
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
            lines.append(
                f"| `{m['release']}` | `{m['workload']}` | {m['codec']} | {m['resolution']} | "
                f"{_fmt_num(m.get('decode_fps'), digits=1)} | {cpu_pair} | {red} | "
                f"{_fmt_num(m.get('stapm_watts'), digits=1)} | {temps} | **{m.get('status', 'PASS')}** |"
            )
    else:
        lines.append("_No VCN media benchmark rows in provided snapshots._")

    # Section 4: Desktop Smoothness & 7 Fault Sysctl Gate.
    lines.extend(["", "## 4. Desktop Smoothness (120 Hz WindowServer) & 7-Sysctl Fault Gate", ""])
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

    # Section 5: Regression Gate Findings.
    lines.extend(["", "## 5. Regression & Stability Gate Verdict", ""])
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
        media_tr.append(
            "<tr>"
            f"<td><code>{_esc(m['release'])}</code></td>"
            f"<td><code>{_esc(m['workload'])}</code></td>"
            f"<td>{_esc(m['codec'])}</td>"
            f"<td>{_esc(m['resolution'])}</td>"
            f"<td class='num'>{_esc(_fmt_num(m.get('decode_fps'), digits=1))}</td>"
            f"<td>{_esc(cpu_pair)}</td>"
            f"<td class='num'>{_esc(_fmt_num(m.get('computed_cpu_reduction_pct'), '%', 1))}</td>"
            f"<td class='num'>{_esc(_fmt_num(m.get('stapm_watts'), digits=1))}</td>"
            f"<td>{_esc(temps)}</td>"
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
    {f'<div class="card">{svg_media}</div>' if svg_media else ''}
    {f'<div class="card">{svg_desktop}</div>' if svg_desktop else ''}
  </section>

  <section class="card">
    <h2>Compute / Blit / Render Backend Comparison</h2>
    {'<table><thead><tr><th>Release</th><th>Category</th><th>Workload</th><th>Backend</th><th>Latency (ms)</th><th>us/CB</th><th>Speedup vs RADV</th><th>Exactness</th><th>Status</th></tr></thead><tbody>' + ''.join(backend_tr) + '</tbody></table>' if backend_tr else '<p class="meta">No backend benchmark rows in provided snapshots.</p>'}
  </section>

  <section class="card">
    <h2>Media &amp; Power (VCN 4.0.2)</h2>
    {'<table><thead><tr><th>Release</th><th>Workload</th><th>Codec</th><th>Res</th><th>Decode FPS</th><th>CPU% (HW / SW)</th><th>CPU Red.</th><th>STAPM (W)</th><th>GFX / SoC / CPU (&deg;C)</th><th>Status</th></tr></thead><tbody>' + ''.join(media_tr) + '</tbody></table>' if media_tr else '<p class="meta">No VCN media benchmark rows in provided snapshots.</p>'}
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
        snap = load_snapshot_file(path, release_override=override)
        # Scrub snapshot fields immediately before aggregation.
        clean_dict = scrub_pii_obj(
            snap.to_dict(),
            usernames=extra_usernames,
            hostnames=extra_hostnames,
            serials=extra_serials,
            scrub_uuids=True,
        )
        # Rebuild scrubbed snapshot from clean dict.
        snapshots.append(_snapshot_from_normalized_dict(clean_dict))

    report = aggregate_dashboard(
        snapshots,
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
        )
        for m in (d.get("media") or ())
    )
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
    )


# --------------------------------------------------------------------------- #
# CLI Entry Point
# --------------------------------------------------------------------------- #

def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="nullarc_bench_dashboard.py",
        description=(
            "NullArc Public Reproducible Performance & Stability Benchmark Dashboard "
            "(stdlib-only Python 3, 100% offline)."
        ),
    )
    parser.add_argument(
        "--inputs",
        nargs="+",
        required=True,
        help="One or more input JSON files (nullarc_compat_matrix, nullarc_bench, or benchmark snapshots). First input is baseline.",
    )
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


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    try:
        report, md_text, _html_text, _json_text = generate_dashboard(
            args.inputs,
            release_names=args.release_name,
            fail_on_regression_pct=args.fail_on_regression,
            out_md=args.out_md,
            out_html=args.out_html,
            out_json=args.out_json,
            extra_usernames=args.redact_user,
            extra_hostnames=args.redact_host,
            extra_serials=args.redact_serial,
        )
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
