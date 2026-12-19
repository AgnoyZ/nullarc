#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Unified, strictly offline CI test runner for NullArc.

Runs deterministic, CPU-only regression suites across five logical groups
(`nmplugin`, `render`, `compute`, `vcn`, `security`) plus compile checks and
`.github/scripts/privacy_audit.py`.

Safety guarantees:
  - Always runs subprocesses under `nice -n 15` with bounded concurrency
    (`--jobs`, default 2).
  - Clears ambient live-host `NVMTL_*` / `PHXVCNVT_REAL` / `NMXVT` env vars so
    offline tests stay deterministic even when invoked from a live NullArc
    macOS desktop session.
  - Strictly offline: NEVER executes live GPU probes (`--i-understand-live-gpu`)
    or mutates host system state.
  - Serializes `make` invocations on an internal lock while running pure Python
    suites concurrently up to `--jobs`, preventing parallel `make` object races
    in `build/`.
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import dataclasses
import datetime as _dt
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import threading
import time
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple


SCHEMA_VERSION = "nullarc-offline-ci/1"
REPO_ROOT = Path(__file__).resolve().parents[1]

VALID_GROUPS: Tuple[str, ...] = ("nmplugin", "render", "compute", "vcn", "security")
ALL_GROUP_CHOICES: Tuple[str, ...] = VALID_GROUPS + ("all",)

# Ambient desktop/driver environment variables stripped from every offline
# test subprocess so live-host nvrm610.conf exports cannot leak into offline
# fail-closed unit assertions.
STRIPPED_ENV_VARS: Tuple[str, ...] = (
    "NVMTL_VCNVT",
    "NVMTL_VCN_VT",
    "NVMTL_NVENCVT",
    "NMXVT",
    "PHXVCNVT_REAL",
    "NVMTL_COMPUTE_BACKEND",
    "NVMTL_BLIT_BACKEND",
    "NVMTL_NATIVE_RENDER_G0",
    "NVMTL_NATIVE_RENDER_G05",
    "NVMTL_NATIVE_RENDER_G1",
    "NVMTL_NATIVE_RENDER_G2",
    "NVMTL_AIR_COMPILER",
    "NVMTL_AIR_COMPILER_TEX",
    "NVMTL_ALLOW_NN",
    "NVMTL_COMPUTE_WAVE_SIZE",
    "NVMTL_APP_PROFILES",
    "RADV_PERFTEST",
)

# Forbidden live-GPU / system-mutating tokens checked by self-audit and tests.
FORBIDDEN_TOKENS: Tuple[str, ...] = (
    "--i-understand-live-gpu",
    "kmutil",
    "codesign --force",
    "sysctl -w",
)


@dataclasses.dataclass(frozen=True)
class SuiteSpec:
    """Declarative specification for one strictly offline CI suite."""

    name: str
    group: str
    command: Tuple[str, ...]
    description: str
    uses_make: bool = False
    timeout_s: Optional[int] = None


def build_suite_catalog() -> List[SuiteSpec]:
    """Return the canonical, strictly offline NullArc CI suite catalog."""
    py = sys.executable or "python3"
    return [
        # -------------------------------------------------------------------
        # Group: nmplugin (Metal plugin C/Python suites, Tessellation, syntax)
        # -------------------------------------------------------------------
        SuiteSpec(
            name="nmplugin-compile",
            group="nmplugin",
            command=("make", "-j1", "check-nmplugin-compile"),
            description="Syntax-only compile check for all nmplugin C/ObjC TUs",
            uses_make=True,
        ),
        SuiteSpec(
            name="nmplugin-wave-size",
            group="nmplugin",
            command=("make", "-j1", "test-nmplugin-wave-size"),
            description="RDNA 3 Wave32 compute interlock & variant pin wiring",
            uses_make=True,
        ),
        SuiteSpec(
            name="nmplugin-app-profile",
            group="nmplugin",
            command=("make", "-j1", "test-nmplugin-app-profile-wiring"),
            description="Per-app compile/runtime profile parser & cache-key wiring",
            uses_make=True,
        ),
        SuiteSpec(
            name="nmplugin-tess-synth",
            group="nmplugin",
            command=("make", "-j1", "test-nmplugin-tess-synth"),
            description="Tessellation synthetic offline unit harness (ASan/UBSan)",
            uses_make=True,
        ),
        SuiteSpec(
            name="nmplugin-tess-wiring",
            group="nmplugin",
            command=("make", "-j1", "test-nmplugin-tess-wiring"),
            description="Tessellation pipeline & encoder wiring verification",
            uses_make=True,
        ),
        SuiteSpec(
            name="nmplugin-cache",
            group="nmplugin",
            command=("make", "-j1", "test-nmplugin-cache-integrity", "test-nmplugin-cache-wiring"),
            description="Shader cache record integrity & wiring offline tests",
            uses_make=True,
        ),
        SuiteSpec(
            name="nmplugin-descriptors",
            group="nmplugin",
            command=(
                "make",
                "-j1",
                "test-nmplugin-sampler-key",
                "test-nmplugin-desc-array",
                "test-nmplugin-rt-descriptors",
                "test-nmplugin-vertex-amplification",
                "test-nmplugin-descriptor-mask",
            ),
            description="Sampler, descriptor array, RT descriptor, vertex-amp & descriptor mask suites",
            uses_make=True,
        ),
        SuiteSpec(
            name="nmplugin-surface-and-render-guards",
            group="nmplugin",
            command=(
                "make",
                "-j1",
                "test-nmplugin-surface-key",
                "test-nmplugin-surface-epoch",
                "test-nmplugin-surfshare",
                "test-nmplugin-surface-commit-wait",
                "test-nmplugin-render-surface-clear",
                "test-nmplugin-render-pass-integrity",
                "test-nmplugin-packed-yuv422",
                "test-nmplugin-metal-capabilities",
                "test-nmplugin-device-loss",
                "test-nmplugin-release-logging",
                "test-nmplugin-video-decode",
            ),
            description="Surface sharing, commit-wait, render-pass, YUV422, caps, device-loss & logging suites",
            uses_make=True,
        ),
        SuiteSpec(
            name="nmplugin-py-guards",
            group="nmplugin",
            command=(
                py,
                "-B",
                "-c",
                (
                    "import subprocess, sys; "
                    "tests = ["
                    "'tests/test_windowserver_opt.py', "
                    "'tests/test_nmplugin_ws_mark_once.py', "
                    "'tests/test_nmplugin_multisample_copy_guard.py', "
                    "'tests/test_nmplugin_upload_ring.py', "
                    "'tests/test_nmplugin_nmxvt_registration.py', "
                    "'tests/test_translator_pipeline.py'"
                    "]; "
                    "[subprocess.run([sys.executable, '-B', t], check=True) for t in tests]"
                ),
            ),
            description="WindowServer opt, mark-once, MSAA guard, upload ring, NMXVT reg & translator pipeline",
            uses_make=False,
        ),
        # -------------------------------------------------------------------
        # Group: compute (Native Compute P0/P1/P2/P3B, Blit, Stage 3 AIR->NIR)
        # -------------------------------------------------------------------
        SuiteSpec(
            name="compute-compile-checks",
            group="compute",
            command=(
                "make",
                "-j1",
                "check-native-compute-compile",
                "check-native-compute-r3n",
                "check-native-blit-compile",
            ),
            description="Strict C11/C++17 syntax checks for native compute & blit TUs",
            uses_make=True,
        ),
        SuiteSpec(
            name="compute-native-backend",
            group="compute",
            command=("make", "-j1", "test-native-compute-backend"),
            description="Native compute P0/P1/P2 PM4 encoder, Set-0 & mock transport suite",
            uses_make=True,
        ),
        SuiteSpec(
            name="compute-native-blit",
            group="compute",
            command=("make", "-j1", "test-native-blit"),
            description="Native blit P3B CP-DMA offline encoder & mock suite",
            uses_make=True,
        ),
        SuiteSpec(
            name="compute-radv-isa-selftest",
            group="compute",
            command=("make", "-j1", "radv-isa-extract-selftest"),
            description="RADV ISA extractor offline selftest",
            uses_make=True,
        ),
        SuiteSpec(
            name="compute-stage3-air-nir-offline",
            group="compute",
            command=(
                py,
                "-B",
                "-c",
                (
                    "import subprocess, sys; "
                    "tests = ["
                    "'tests/test_stage3_air_nir_poc.py', "
                    "'tests/test_stage3_phase1.py', "
                    "'tests/test_stage3_phase2.py', "
                    "'tests/test_stage3_phase3.py', "
                    "'tests/test_stage3_phase4a.py', "
                    "'tests/test_stage3_phase4b.py', "
                    "'tests/test_stage3_phase5.py', "
                    "'tests/test_stage3_phase6.py', "
                    "'tests/test_stage3_phase7.py', "
                    "'tests/test_stage3_phase8.py', "
                    "'tests/test_stage3_phase9_graphics.py', "
                    "'tests/test_stage3_3d_fixtures.py', "
                    "'tests/test_stage3_graphics_abi_v2.py', "
                    "'tests/test_stage3_phase10_tex_cov.py', "
                    "'tests/test_stage3_phase11_tex85_gfx.py'"
                    "]; "
                    "[subprocess.run([sys.executable, '-B', t], check=True) for t in tests]"
                ),
            ),
            description="Stage 3 AIR->NIR offline ABI, frontend, loader & graphics fixture suites",
            uses_make=False,
        ),
        # -------------------------------------------------------------------
        # Group: render (Native Render G0/G0.5/G1/G2 & Display offline suites)
        # -------------------------------------------------------------------
        SuiteSpec(
            name="render-compile-checks",
            group="render",
            command=(
                "make",
                "-j1",
                "check-native-render-g0-compile",
                "check-native-render-g05-compile",
                "check-native-render-g1-plan-compile",
                "check-native-render-g1-runtime-compile",
                "check-native-render-g2-compile",
                "check-native-render-g2-runtime-compile",
            ),
            description="Strict C11 compile checks for Native Render G0/G0.5/G1/G2",
            uses_make=True,
        ),
        SuiteSpec(
            name="render-native-g0-g05",
            group="render",
            command=("make", "-j1", "test-native-render-g0", "test-native-render-g05"),
            description="Native Render G0 & G0.5 offline suites and live-refusal gate",
            uses_make=True,
        ),
        SuiteSpec(
            name="render-native-g1",
            group="render",
            command=("make", "-j1", "test-native-render-g1-plan", "test-native-render-g1-runtime"),
            description="Native Render G1 multi-layer compositor plan & runtime offline suites",
            uses_make=True,
        ),
        SuiteSpec(
            name="render-native-g2",
            group="render",
            command=(
                "make",
                "-j1",
                "test-native-render-g2",
                "test-native-render-g2-probe",
                "test-native-render-g2-runtime",
                "test-metal-native-render-g2-probe",
            ),
            description="Native Render G2 graphics pipeline, probe & runtime offline suites",
            uses_make=True,
        ),
        SuiteSpec(
            name="render-display-offline",
            group="render",
            command=("make", "-j1", "test-display"),
            description="Display panel-size, DRR refresh & framebuffer sysctl offline suites",
            uses_make=True,
        ),
        # -------------------------------------------------------------------
        # Group: vcn (VCN 4.0.2, VideoToolbox & browser media offline suites)
        # -------------------------------------------------------------------
        SuiteSpec(
            name="vcn-core-offline",
            group="vcn",
            command=("make", "-j1", "test-vcn"),
            description="VCN 4.0.2 decoder/encoder/ring/VM offline C++ suites",
            uses_make=True,
        ),
        SuiteSpec(
            name="vcn-vt-offline",
            group="vcn",
            command=("make", "-j1", "test-vt"),
            description="libphxvcnvt Darwin VideoToolbox offline & fail-closed suites",
            uses_make=True,
        ),
        SuiteSpec(
            name="vcn-browser-and-bundle",
            group="vcn",
            command=(
                py,
                "-B",
                "-c",
                (
                    "import subprocess, sys; "
                    "tests = ["
                    "'tests/test_vcn_vt_takeover_audit.py', "
                    "'tests/test_vcn_browser_hardening.py', "
                    "'tests/test_vcn_video_plugin_bundle.py'"
                    "]; "
                    "[subprocess.run([sys.executable, '-B', t], check=True) for t in tests]"
                ),
            ),
            description="VCN browser hardening, VT takeover audit & plugin bundle offline tests",
            uses_make=False,
        ),
        # -------------------------------------------------------------------
        # Group: security (Security, Recovery, Release, Bench, Health & Privacy)
        # -------------------------------------------------------------------
        SuiteSpec(
            name="security-hardening",
            group="security",
            command=(
                "make",
                "-j1",
                "test-security",
                "test-hw-gen",
                "test-ctx-recovery",
                "test-smcphx",
            ),
            description="NMTrust policy, file safety, HW profiles, ctx recovery & SMCPhx suites",
            uses_make=True,
        ),
        SuiteSpec(
            name="security-ctl-ai-audit",
            group="security",
            command=(
                "make",
                "-j1",
                "test-nullarc-ctl",
                "test-ai",
                "test-sleep-display-audit",
            ),
            description="nullarc-ctl, AI harness & sleep/display audit offline suites",
            uses_make=True,
        ),
        SuiteSpec(
            name="security-release-and-bench",
            group="security",
            command=(
                py,
                "-B",
                "-c",
                (
                    "import subprocess, sys; "
                    "tests = ["
                    "'tests/test_release_pci_matches.py', "
                    "'tests/test_recovery_and_release.py', "
                    "'tests/test_release_v080_pipeline.py', "
                    "'tests/test_nullarc_compat_matrix.py', "
                    "'tests/test_nullarc_bench_dashboard.py', "
                    "'tests/test_nullarc_bench_wave6.py', "
                    "'tests/test_nullarc_health_and_ci.py'"
                    "]; "
                    "[subprocess.run([sys.executable, '-B', t], check=True) for t in tests]"
                ),
            ),
            description="Release pipeline, compat matrix, benchmark dashboard & health/CI unit suites",
            uses_make=False,
        ),
        SuiteSpec(
            name="privacy-audit",
            group="security",
            command=(py, "-B", ".github/scripts/privacy_audit.py"),
            description="Repository-wide privacy & IP leak gate (must report 0 violations)",
            uses_make=False,
        ),
    ]


def build_sanitized_env(base_env: Optional[Dict[str, str]] = None) -> Dict[str, str]:
    """Return an offline-clean subprocess environment without live-host NVMTL overrides."""
    env = dict(os.environ if base_env is None else base_env)
    for key in STRIPPED_ENV_VARS:
        env.pop(key, None)
    env["NULLARC_OFFLINE_CI"] = "1"
    return env


def wrap_with_nice(command: Sequence[str], nice_level: int = 15) -> List[str]:
    """Prefix a command with `nice -n <level>` for desktop smoothness."""
    nice_bin = shutil.which("nice") or "/usr/bin/nice"
    return [nice_bin, "-n", str(nice_level), *command]


def validate_catalog_offline_only(suites: Sequence[SuiteSpec]) -> None:
    """Assert no suite spec contains live-GPU or host-mutating invocations."""
    for suite in suites:
        joined = " ".join(suite.command)
        for token in FORBIDDEN_TOKENS:
            if token in joined:
                raise ValueError(
                    f"Suite {suite.name!r} contains forbidden live/mutating token {token!r}"
                )


def select_suites(
    catalog: Sequence[SuiteSpec],
    groups: Sequence[str],
    only: Optional[Sequence[str]] = None,
) -> List[SuiteSpec]:
    """Filter suites by group list (`all` or subset of VALID_GROUPS) and optional names."""
    if not groups or "all" in groups:
        selected = list(catalog)
    else:
        wanted = set(groups)
        unknown = wanted - set(VALID_GROUPS)
        if unknown:
            raise ValueError(f"Unknown group(s): {', '.join(sorted(unknown))}")
        selected = [s for s in catalog if s.group in wanted]

    if only:
        wanted_names = set(only)
        known_names = {s.name for s in catalog}
        unknown_names = wanted_names - known_names
        if unknown_names:
            raise ValueError(f"Unknown suite name(s): {', '.join(sorted(unknown_names))}")
        selected = [s for s in selected if s.name in wanted_names]

    return selected


def _tail_lines(text: str, max_lines: int = 20) -> List[str]:
    lines = [ln for ln in text.splitlines() if ln.strip()]
    return lines[-max_lines:]


def execute_suite(
    suite: SuiteSpec,
    *,
    repo_root: Path = REPO_ROOT,
    timeout_s: int = 180,
    dry_run: bool = False,
    nice_level: int = 15,
    make_lock: Optional[threading.Lock] = None,
    env: Optional[Dict[str, str]] = None,
) -> Dict[str, Any]:
    """Run a single offline suite (or emit its dry-run plan) and return structured result."""
    effective_timeout = suite.timeout_s if suite.timeout_s is not None else timeout_s
    wrapped = wrap_with_nice(suite.command, nice_level=nice_level)
    cmd_display = " ".join(shlex.quote(tok) for tok in wrapped)

    if dry_run:
        return {
            "name": suite.name,
            "group": suite.group,
            "description": suite.description,
            "command": wrapped,
            "command_str": cmd_display,
            "status": "DRY_RUN",
            "returncode": 0,
            "duration_s": 0.0,
            "timeout_s": effective_timeout,
            "output_tail": [],
        }

    run_env = build_sanitized_env(env)
    t0 = time.monotonic()

    def _invoke() -> Dict[str, Any]:
        try:
            proc = subprocess.run(
                wrapped,
                cwd=str(repo_root),
                env=run_env,
                capture_output=True,
                text=True,
                timeout=effective_timeout,
                check=False,
            )
            dt = round(time.monotonic() - t0, 3)
            combined = (proc.stdout or "") + ("\n" + proc.stderr if proc.stderr else "")
            status = "PASS" if proc.returncode == 0 else "FAIL"
            return {
                "name": suite.name,
                "group": suite.group,
                "description": suite.description,
                "command": wrapped,
                "command_str": cmd_display,
                "status": status,
                "returncode": proc.returncode,
                "duration_s": dt,
                "timeout_s": effective_timeout,
                "output_tail": _tail_lines(combined, 25) if status != "PASS" else [],
            }
        except subprocess.TimeoutExpired as exc:
            dt = round(time.monotonic() - t0, 3)
            out_s = (exc.stdout or "") if isinstance(exc.stdout, str) else ""
            err_s = (exc.stderr or "") if isinstance(exc.stderr, str) else ""
            return {
                "name": suite.name,
                "group": suite.group,
                "description": suite.description,
                "command": wrapped,
                "command_str": cmd_display,
                "status": "TIMEOUT",
                "returncode": -1,
                "duration_s": dt,
                "timeout_s": effective_timeout,
                "output_tail": _tail_lines(out_s + "\n" + err_s, 25),
            }
        except OSError as exc:
            dt = round(time.monotonic() - t0, 3)
            return {
                "name": suite.name,
                "group": suite.group,
                "description": suite.description,
                "command": wrapped,
                "command_str": cmd_display,
                "status": "ERROR",
                "returncode": -1,
                "duration_s": dt,
                "timeout_s": effective_timeout,
                "output_tail": [str(exc)],
            }

    if suite.uses_make and make_lock is not None:
        with make_lock:
            return _invoke()
    return _invoke()


def run_ci(
    suites: Sequence[SuiteSpec],
    *,
    repo_root: Path = REPO_ROOT,
    jobs: int = 2,
    timeout_s: int = 180,
    dry_run: bool = False,
    fail_fast: bool = False,
    nice_level: int = 15,
    on_result: Optional[Callable[[Dict[str, Any]], None]] = None,
) -> Dict[str, Any]:
    """Execute selected offline suites with bounded concurrency and return summary report."""
    validate_catalog_offline_only(suites)
    bounded_jobs = max(1, int(jobs))
    t_start = time.monotonic()

    results_by_name: Dict[str, Dict[str, Any]] = {}
    make_lock = threading.Lock()
    stop_event = threading.Event()

    if dry_run or fail_fast or bounded_jobs == 1:
        for suite in suites:
            if stop_event.is_set():
                results_by_name[suite.name] = {
                    "name": suite.name,
                    "group": suite.group,
                    "description": suite.description,
                    "command": wrap_with_nice(suite.command, nice_level=nice_level),
                    "command_str": " ".join(
                        shlex.quote(t) for t in wrap_with_nice(suite.command, nice_level=nice_level)
                    ),
                    "status": "SKIPPED",
                    "returncode": 0,
                    "duration_s": 0.0,
                    "timeout_s": suite.timeout_s if suite.timeout_s is not None else timeout_s,
                    "output_tail": [],
                }
                continue
            res = execute_suite(
                suite,
                repo_root=repo_root,
                timeout_s=timeout_s,
                dry_run=dry_run,
                nice_level=nice_level,
                make_lock=make_lock,
            )
            results_by_name[suite.name] = res
            if on_result:
                on_result(res)
            if fail_fast and res["status"] not in ("PASS", "DRY_RUN"):
                stop_event.set()
    else:
        with ThreadPoolExecutor(max_workers=bounded_jobs) as pool:
            future_map = {
                pool.submit(
                    execute_suite,
                    suite,
                    repo_root=repo_root,
                    timeout_s=timeout_s,
                    dry_run=False,
                    nice_level=nice_level,
                    make_lock=make_lock,
                ): suite
                for suite in suites
            }
            for fut in as_completed(future_map):
                res = fut.result()
                results_by_name[res["name"]] = res
                if on_result:
                    on_result(res)

    ordered_results = [results_by_name[s.name] for s in suites]
    total_duration = round(time.monotonic() - t_start, 3)

    counts = {
        "total": len(ordered_results),
        "passed": sum(1 for r in ordered_results if r["status"] == "PASS"),
        "failed": sum(1 for r in ordered_results if r["status"] in ("FAIL", "ERROR")),
        "timed_out": sum(1 for r in ordered_results if r["status"] == "TIMEOUT"),
        "dry_run": sum(1 for r in ordered_results if r["status"] == "DRY_RUN"),
        "skipped": sum(1 for r in ordered_results if r["status"] == "SKIPPED"),
    }

    if dry_run:
        overall = "DRY_RUN"
    elif counts["failed"] > 0 or counts["timed_out"] > 0:
        overall = "FAIL"
    else:
        overall = "PASS"

    return {
        "schema": SCHEMA_VERSION,
        "generated_at_utc": _dt.datetime.now(_dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "offline_only": True,
        "dry_run": dry_run,
        "fail_fast": fail_fast,
        "jobs": bounded_jobs,
        "nice_level": nice_level,
        "timeout_s": timeout_s,
        "overall": overall,
        "duration_s": total_duration,
        "counts": counts,
        "suites": ordered_results,
    }


def format_markdown_summary(report: Dict[str, Any]) -> str:
    """Render a concise Markdown summary table for PRs and CI artifacts."""
    c = report["counts"]
    lines = [
        f"# NullArc Offline CI Summary — **{report['overall']}**",
        "",
        (
            f"- **Mode:** `{'dry-run' if report['dry_run'] else 'offline-exec'}` "
            f"(`nice -n {report['nice_level']}`, `--jobs {report['jobs']}`, "
            f"`timeout={report['timeout_s']}s`)"
        ),
        (
            f"- **Totals:** `{c['total']}` suites — "
            f"`{c['passed']}` PASS, `{c['failed']}` FAIL, "
            f"`{c['timed_out']}` TIMEOUT, `{c['skipped']}` SKIPPED, "
            f"`{c['dry_run']}` DRY_RUN (`{report['duration_s']:.2f}s`)"
        ),
        "",
        "| Suite | Group | Status | Duration (s) | Description |",
        "|---|---|---|---:|---|",
    ]
    for r in report["suites"]:
        desc = r["description"].replace("|", "\\|")
        lines.append(
            f"| `{r['name']}` | `{r['group']}` | **{r['status']}** | {r['duration_s']:.2f} | {desc} |"
        )
    return "\n".join(lines) + "\n"


def format_human_summary(report: Dict[str, Any]) -> str:
    """Render a compact terminal summary."""
    c = report["counts"]
    lines = [
        f"NullArc Offline CI — OVERALL: {report['overall']} "
        f"({c['passed']} PASS / {c['failed']} FAIL / {c['timed_out']} TIMEOUT / "
        f"{c['skipped']} SKIPPED / {c['dry_run']} DRY_RUN in {report['duration_s']:.2f}s)",
        "-" * 78,
    ]
    for r in report["suites"]:
        lines.append(
            f"[{r['status']:7s}] {r['duration_s']:6.2f}s  {r['group']:8s}  {r['name']}"
        )
        if r["output_tail"]:
            for tail_line in r["output_tail"][-8:]:
                lines.append(f"    | {tail_line}")
    return "\n".join(lines) + "\n"


def parse_args(argv: Optional[List[str]] = None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(
        description="NullArc unified, strictly offline CI test runner (zero live GPU submits)."
    )
    ap.add_argument(
        "--group",
        action="append",
        choices=ALL_GROUP_CHOICES,
        help="Suite group to run (repeatable; default: all).",
    )
    ap.add_argument(
        "--suite",
        action="append",
        metavar="NAME",
        help="Run only specific suite name(s) within the selected group(s).",
    )
    ap.add_argument(
        "--jobs",
        "-j",
        type=int,
        default=2,
        help="Bounded worker concurrency (default: 2).",
    )
    ap.add_argument(
        "--timeout",
        type=int,
        default=180,
        help="Per-suite timeout in seconds (default: 180).",
    )
    ap.add_argument(
        "--dry-run",
        action="store_true",
        help="Print planned offline commands without executing them.",
    )
    ap.add_argument(
        "--fail-fast",
        action="store_true",
        help="Stop immediately on the first failing or timed-out suite.",
    )
    ap.add_argument(
        "--list",
        action="store_true",
        help="List all offline suites and exit 0.",
    )
    ap.add_argument(
        "--json",
        action="store_true",
        help="Print structured JSON summary to stdout.",
    )
    ap.add_argument(
        "--json-out",
        metavar="PATH",
        help="Write structured JSON summary to PATH.",
    )
    ap.add_argument(
        "--markdown-out",
        metavar="PATH",
        help="Write Markdown summary table to PATH.",
    )
    ap.add_argument(
        "--quiet",
        action="store_true",
        help="Suppress live per-suite progress lines.",
    )
    return ap.parse_args(argv)


def main(argv: Optional[List[str]] = None) -> int:
    args = parse_args(argv)
    catalog = build_suite_catalog()
    validate_catalog_offline_only(catalog)

    groups = args.group or ["all"]
    try:
        selected = select_suites(catalog, groups, only=args.suite)
    except ValueError as exc:
        sys.stderr.write(f"error: {exc}\n")
        return 2

    if args.list:
        for s in selected:
            sys.stdout.write(f"{s.group:9s}  {s.name:36s}  {s.description}\n")
        return 0

    def _progress(res: Dict[str, Any]) -> None:
        if not args.quiet and not args.json:
            sys.stderr.write(
                f"[{res['status']:7s}] {res['duration_s']:6.2f}s  {res['group']:8s}  {res['name']}\n"
            )
            sys.stderr.flush()

    report = run_ci(
        selected,
        repo_root=REPO_ROOT,
        jobs=args.jobs,
        timeout_s=args.timeout,
        dry_run=args.dry_run,
        fail_fast=args.fail_fast,
        nice_level=15,
        on_result=_progress,
    )

    if args.json_out:
        out_path = Path(args.json_out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    if args.markdown_out:
        md_path = Path(args.markdown_out)
        md_path.parent.mkdir(parents=True, exist_ok=True)
        md_path.write_text(format_markdown_summary(report), encoding="utf-8")

    if args.json:
        sys.stdout.write(json.dumps(report, indent=2) + "\n")
    else:
        sys.stdout.write(format_human_summary(report))

    return 0 if report["overall"] in ("PASS", "DRY_RUN") else 1


if __name__ == "__main__":
    sys.exit(main())
