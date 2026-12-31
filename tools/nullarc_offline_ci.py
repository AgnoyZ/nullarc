#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Unified, strictly offline CI test runner for NullArc.

Runs deterministic, CPU-only regression suites across ten logical groups
(`nmplugin`, `nmplugin-compile`, `native-metal`, `render`, `compute`,
`stage3-air-nir`, `vcn`, `winsys`, `security`, `privacy`) plus compile checks
and `.github/scripts/privacy_audit.py`. A suite may carry extra group tags
(e.g. `compute-native-blit` also belongs to `native-metal`) so the legacy
groups stay 100% backward compatible while new sweeps can select focused
subsets.

Safety guarantees:
  - Runs subprocesses at the requested priority with bounded concurrency
    (`--jobs`, defaulting to a host-aware 4-8 workers).
  - Clears ambient live-host `NVMTL_*` / `PHXVCNVT_REAL` / `NMXVT` env vars so
    offline tests stay deterministic even when invoked from a live NullArc
    macOS desktop session.
  - Strictly offline: NEVER executes live GPU probes (`--i-understand-live-gpu`)
    or mutates host system state.
  - Uses deterministic per-target resource locks for `make` invocations.
    Independent targets can build concurrently while shared targets remain serialized.
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from contextlib import ExitStack
import dataclasses
import datetime as _dt
import json
import os
from pathlib import Path
import shlex
import shutil
import signal
import subprocess
import sys
import threading
import time
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple


SCHEMA_VERSION = "nullarc-offline-ci/1"
REPO_ROOT = Path(__file__).resolve().parents[1]

VALID_GROUPS: Tuple[str, ...] = (
    "nmplugin",
    "nmplugin-compile",
    "native-metal",
    "render",
    "compute",
    "stage3-air-nir",
    "vcn",
    "winsys",
    "security",
    "privacy",
)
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
    "NVMTL_AIR_STRICT",
    "NVMTL_AIR_COMPILER_TEX",
    "NVMTL_AIR_COMPILER_PHASE15",
    "NVMTL_AIR_COMPILER_FC",
    "NVMTL_AIR_COMPILER_ARGBUF",
    "NVMTL_AIR_COMPILER_TEX3D",
    "NVMTL_AIR_GRAPHICS_COMPILER",
    "NVMTL_AIR_NIR_DYLIB",
    "NVMTL_AIR_NIR_CACHE",
    "NVMTL_AIR_NIR_CACHE_DIR",
    "NVMTL_RENDER_G2_AIR_NIR",
    "NVMTL_RENDER_G2_STANDALONE",
    "NVMTL_G2_TEST_DYLIB",
    "NVMTL_RENDER_SHADOW_DIFF",
    "NVMTL_RENDER_SHADOW_DIFF_TOL",
    "NVMTL_RENDER_SHADOW_DIFF_MAX_LOGS",
    "NVMTL_RENDER_PRESENT",
    "NULLARC_AIR_FC_SPEC",
    "NVMTL_ALLOW_NN",
    "NVMTL_COMPUTE_WAVE_SIZE",
    "NVMTL_APP_PROFILES",
    "NVMTL_WS_HOTPATH_OPT",
    "NVMTL_WS_SHARE_ROOT_BACKING",
    "NVMTL_BACKEND",
    "NVMTL_NATIVE_BUS_CACHE_DIR",
    "NVMTL_NATIVE_BUS_SHADOW_DIFF",
    "NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED",
    "NVMTL_NATIVE_BUS_TAKEOVER",
    "NVMTL_NATIVE_BUS_LOG",
    "NVMTL_NATIVE_BUS_PRESENT",
    "NVMTL_PHX_SURFSHARE",
    "NVMTL_PHX_SS_EVIDENCE",
    "NVMTL_PHX_SS_SAMPLE_MS",
    "NVMTL_CONF_SET",
    "RADV_PERFTEST",
    "PHX_VCN_ZEROCOPY_OUT",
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
    extra_groups: Tuple[str, ...] = ()


def suite_groups(suite: SuiteSpec) -> Tuple[str, ...]:
    """Return every group tag a suite belongs to (primary group first)."""
    groups: List[str] = [suite.group]
    for g in suite.extra_groups:
        if g not in groups:
            groups.append(g)
    return tuple(groups)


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
            extra_groups=("nmplugin-compile",),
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
                "test-nmplugin-surfshare-lifecycle",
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
            name="nmplugin-ws-hotpath",
            group="nmplugin",
            command=("make", "-j1", "test-ws-hotpath"),
            description="WindowServer 120Hz CPU hot-path cache, state elision, concurrency & equivalence (ASan/UBSan)",
            uses_make=True,
        ),
        SuiteSpec(
            name="nmplugin-ws-stutter-rootfix",
            group="nmplugin",
            command=(
                "make",
                "-j1",
                "test-ws-schedule-after-writes",
                "test-nmplugin-surface-keep",
                "test-nmplugin-phxn-wait-zero",
            ),
            description="Wave 8B RC1/RC2/RC3: schedule-after-writes policy, surface-keep caps/accounting, WAITSEQ zero timeout",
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
                    "'tests/test_nmplugin_surface_root_share.py', "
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
        # Group: compute (Native Compute P0/P1/P2/P3, Blit, Stage 3 AIR->NIR)
        # -------------------------------------------------------------------
        SuiteSpec(
            name="compute-compile-checks",
            group="compute",
            extra_groups=("native-metal",),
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
            extra_groups=("native-metal",),
            command=("make", "-j1", "test-native-compute-backend"),
            description="Native compute P0/P1/P2/P3 PM4 encoder, Set-0 & mock transport suite",
            uses_make=True,
        ),
        SuiteSpec(
            name="compute-native-blit",
            group="compute",
            extra_groups=("native-metal",),
            command=("make", "-j1", "test-native-blit"),
            description="Native blit P3B CP-DMA encoder + P8-2 standalone blit/copy/mipmap engine suite",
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
            extra_groups=("stage3-air-nir",),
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
            description="Stage 3 AIR->NIR offline ABI, frontend, loader & graphics fixture suites (phase 1-11)",
            uses_make=False,
        ),
        # -------------------------------------------------------------------
        # Group: stage3-air-nir (PR #133/#149 phase 12-13 & C loader ASan suite)
        # -------------------------------------------------------------------
        SuiteSpec(
            name="stage3-air-nir-phase12-13",
            group="stage3-air-nir",
            extra_groups=("compute",),
            command=(
                "make",
                "-j1",
                "check-stage3-air-nir-phase12",
                "check-stage3-air-nir-phase13",
            ),
            description="Stage 3 phase 12 (texture2d_array) & phase 13 (texture3d/cube + fail-closed gates)",
            uses_make=True,
        ),
        SuiteSpec(
            name="stage3-air-nir-phase14-15",
            group="stage3-air-nir",
            extra_groups=("compute",),
            command=(
                "make",
                "-j1",
                "check-stage3-air-nir-phase14",
                "check-stage3-air-nir-phase15",
            ),
            description="Stage 3 phase 14 (FC/argbuf/gfx coverage) & phase 15 (opt-in loader unblocking + roadmap)",
            uses_make=True,
        ),
        SuiteSpec(
            name="stage3-air-nir-phase16",
            group="stage3-air-nir",
            extra_groups=("compute",),
            command=(
                "make",
                "-j1",
                "check-stage3-air-nir-phase16",
            ),
            description="Stage 3 phase 16 (MRT1+discard lowering, visible-fn fail-closed, disk ISA cache warm-start)",
            uses_make=True,
        ),
        SuiteSpec(
            name="stage3-air-nir-phase17",
            group="stage3-air-nir",
            extra_groups=("compute",),
            command=(
                "make",
                "-j1",
                "check-stage3-air-nir-phase17",
            ),
            description="Stage 3 phase 17 (air.patch VS lowering + W8-C1b gemv native Set-0 inline PC mask)",
            uses_make=True,
        ),
        SuiteSpec(
            name="wave9a-g2-air-nir",
            group="stage3-air-nir",
            extra_groups=("render", "compute"),
            command=(
                "make",
                "-j1",
                "check-wave9a-g2-air-nir",
            ),
            description="Wave 9A W9-NATIVE: opt-in AIR->NIR Graphics ABI v2 -> Native Render G2 bridge, shadow-diff sink & present contract",
            uses_make=True,
        ),
        SuiteSpec(
            name="wave10-air-nir-multibuf-fc",
            group="stage3-air-nir",
            extra_groups=("render", "compute"),
            command=(
                "make",
                "-j1",
                "check-wave10-air-nir-multibuf-fc",
            ),
            description="Wave 10 W10-NM3: AIR->NIR multi-buffer/inline-scalar/multi-texture GFX11 layout contract + Metal FC persistent ISA cache wiring",
            uses_make=True,
        ),
        SuiteSpec(
            name="stage3-air-nir-isa-cache",
            group="stage3-air-nir",
            command=(
                "make",
                "-j1",
                "test-air-nir-isa-cache",
            ),
            description="AIR->NIR disk ISA cache glue ASan/UBSan suite (cold/warm parity, corruption, kill-switch, concurrency, bounds)",
            uses_make=True,
        ),
        SuiteSpec(
            name="stage3-air-nir-loader",
            group="stage3-air-nir",
            command=(
                "sh",
                "-c",
                "make -j1 build/tests/test_air_nir_loader && "
                "ASAN_OPTIONS=detect_leaks=0 build/tests/test_air_nir_loader",
            ),
            description="nvmtl_air_nir_loader C11 ASan/UBSan ABI + fail-closed runtime guard unit suite",
            uses_make=True,
        ),
        SuiteSpec(
            name="offline-test-build-safety",
            group="stage3-air-nir",
            extra_groups=("compute",),
            command=(py, "-B", "tests/test_offline_test_build.py"),
            description=(
                "Item 311: safe atomic publication, per-target locking, complete dependency rebuilds "
                "and preserved flags for shared offline C test binaries (loader/native backend)"
            ),
            uses_make=False,
        ),
        SuiteSpec(
            name="wave16-nm1-air-nir-phase18",
            group="stage3-air-nir",
            extra_groups=("compute",),
            command=("make", "-j1", "check-stage3-air-nir-phase18"),
            description=(
                "Wave 16 W16-NM1 (Item 266): AIR->NIR graphics FC specialization contract, "
                "point_coord/base_instance sysvals, sampling completeness & 2D-array/depth2d opt-in "
                "guards (Mesa dylib/phase1 integration runs when MESA_DIR/MESA_BUILD are set)"
            ),
            uses_make=True,
        ),
        # -------------------------------------------------------------------
        # Group: native-metal (Standalone Native Metal C11 suites, PR #138-#148)
        # -------------------------------------------------------------------
        SuiteSpec(
            name="native-metal-compute-p3",
            group="native-metal",
            extra_groups=("compute",),
            command=(
                "make",
                "-j1",
                "test-native-compute-p3",
                "test-metal-native-compute-p3-probe",
                "test-native-compute-metal-e2e",
            ),
            description="Native Compute P3 GFX11 storage UAV, AIR P2/P3 bridge, Metal probes & compute E2E offline suite",
            uses_make=True,
        ),
        SuiteSpec(
            name="native-metal-render-multipass",
            group="native-metal",
            extra_groups=("render",),
            command=(
                "make",
                "-j1",
                "check-native-render-multipass-compile",
                "test-native-render-multipass",
            ),
            description="Native Render P6-2 unified multi-pass & RT-to-texture coordinator suite",
            uses_make=True,
        ),
        SuiteSpec(
            name="native-metal-isa-cache",
            group="native-metal",
            command=("make", "-j1", "test-native-isa-cache"),
            description="Standalone GFX11 ISA disk persistence cache & atomic prewarm engine suite",
            uses_make=True,
        ),
        SuiteSpec(
            name="native-metal-scratch-heap-sync",
            group="native-metal",
            command=("make", "-j1", "test-native-scratch-heap-sync"),
            description="Native Metal scratch allocator, MTLHeap GPUVM & cross-queue timeline sync suite",
            uses_make=True,
        ),
        SuiteSpec(
            name="native-metal-device-cmdsched",
            group="native-metal",
            command=("make", "-j1", "test-native-device-cmdsched"),
            description="Standalone Native Metal device layer & command scheduler offline suite",
            uses_make=True,
        ),
        SuiteSpec(
            name="native-metal-render-ext",
            group="native-metal",
            extra_groups=("render",),
            command=(
                "make",
                "-j1",
                "check-native-render-ext-compile",
                "test-native-render-ext",
            ),
            description="Native Render P7-3 Present IOSurface, MSAA/resolve & indirect PM4 extensions",
            uses_make=True,
        ),
        SuiteSpec(
            name="native-metal-argbuf-funcconst",
            group="native-metal",
            command=("make", "-j1", "test-native-argbuf-funcconst"),
            description="Native Metal Argument Buffers (Tier 1/2) & Function Constants runtime suite",
            uses_make=True,
        ),
        SuiteSpec(
            name="native-metal-icb-query",
            group="native-metal",
            command=("make", "-j1", "test-native-icb-query"),
            description="Native Metal ICB & occlusion/timestamp query foundation offline suite",
            uses_make=True,
        ),
        SuiteSpec(
            name="native-metal-core-runtime",
            group="native-metal",
            command=("make", "-j1", "test-native-core-runtime"),
            description="Standalone Native Metal core runtime orchestrator offline suite",
            uses_make=True,
        ),
        SuiteSpec(
            name="native-metal-unified-bus",
            group="native-metal",
            command=("make", "-j1", "check-native-metal-bus-compile", "test-native-metal-bus"),
            description="Unified opt-in Native Metal bus + Wave 7C P10-2 ObjC encode bridge offline suite",
            uses_make=True,
        ),
        SuiteSpec(
            name="native-metal-bus-phx-bridge",
            group="native-metal",
            command=("make", "-j1", "test-native-bus-phx-bridge"),
            description="Production borrowed/owned PhxBringup ('N48N') transport wiring lifecycle & W8-N1 contract",
            uses_make=True,
        ),
        SuiteSpec(
            name="native-metal-present-closure",
            group="render",
            extra_groups=("native-metal",),
            command=(
                "make",
                "-j1",
                "check-native-present-closure-compile",
                "test-native-present-closure",
            ),
            description="W8-N2 ASan/UBSan NVMTL_RENDER_PRESENT=1 present gate, telemetry counters & fail-closed guards",
            uses_make=True,
        ),
        SuiteSpec(
            name="render-present-drawable-probe",
            group="render",
            extra_groups=("native-metal",),
            command=("make", "-j1", "test-metal-native-present-probe"),
            description="W8-N2 / W10-NM2 offline CAMetalLayer headless+windowed present probe source/compile/CLI suite",
            uses_make=True,
        ),
        SuiteSpec(
            name="native-metal-bus-takeover-probe",
            group="native-metal",
            command=("make", "-j1", "test-metal-native-bus-takeover-probe"),
            description="W10-NM2 offline Blit/Sync TAKEOVER probe source/compile/CLI suite (default RADV vs shadow-only vs takeover)",
            uses_make=True,
        ),
        SuiteSpec(
            name="wave12-nm1-bus-takeover-hang-fix",
            group="native-metal",
            command=("make", "-j1", "test-wave12-nm1"),
            description="W12-NM1 VMIDB_SHARED TAKEOVER CP-DMA-only blit safety, headless present window gate & success evidence fields",
            uses_make=True,
        ),
        SuiteSpec(
            name="wave13-nm2-windowed-present-attach-fix",
            group="native-metal",
            command=("make", "-j1", "test-wave13-nm2"),
            description=(
                "W13-NM2 pure-CPU simulated first-frame attach classification, injected queries, "
                "offline load-record guard, link/entry preflight; manual real-window entry not run"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="wave13-nm1-g2-depth-stencil-deep-fix",
            group="native-metal",
            command=("make", "-j1", "test-wave13-nm1"),
            description="W13-NM1 G2 depth/stencil deep fix: DB_RENDER_CONTROL normal-render mode, host plane clear, Mesa GFX11 register parity",
            uses_make=True,
        ),
        SuiteSpec(
            name="wave14-nm2-multiframe-present-e2e-telemetry",
            group="native-metal",
            command=("make", "-j1", "test-wave14-nm2"),
            description="W14-NM2 multi-frame present/resize SurfaceShare lifecycle, 4-stage bus E2E, per-app opt-in guard & structured telemetry",
            uses_make=True,
        ),
        SuiteSpec(
            name="wave14-nm1-g2-msaa-formats-indexed-rtt",
            group="native-metal",
            command=("make", "-j1", "test-wave14-nm1"),
            description="W14-NM1 G2 native 4x MSAA resolve, expanded formats + Depth16Unorm, indexed/instanced draws & same-CB RTT",
            uses_make=True,
        ),
        SuiteSpec(
            name="wave14e-shader-pool-reuse-surfshare-exit",
            group="native-metal",
            command=("make", "-j1", "test-wave14e"),
            description="W14E shader ISA registration dedup/reuse (256-slot pool), process-exit SurfaceShare release closure & Case B 6/6 readback",
            uses_make=True,
        ),
        SuiteSpec(
            name="wave15-nm1-g2-multipass-rtt",
            group="native-metal",
            extra_groups=("render",),
            command=("make", "-j1", "test-wave15-nm1"),
            description="W15-NM1 same-CB multi-pass G2 RTT closure default-on under NVMTL_RENDER_G2=1 (kill switch, 3-pass chain, fail-closed MSAA whole CB, shadow-diff span safety, real-dylib G2 bridge)",
            uses_make=True,
        ),
        SuiteSpec(
            name="wave15-nm2-g2-realapp-states-blend-textures",
            group="native-metal",
            command=("make", "-j1", "test-wave15-nm2"),
            description="W15-NM2 G2 real-app dynamic raster states, full Metal blend matrix, multi-texture/sampler Set-0, real-dylib bridge & offline real-app probe",
            uses_make=True,
        ),
        SuiteSpec(
            name="wave15c-g2-color-clear-isa-realapp-audit",
            group="native-metal",
            extra_groups=("render",),
            command=("make", "-j1", "test-wave15c"),
            description="W15C (Item 264) nvmtl_native_async_register_shader accepts GFX11 s_endpgm+5x s_code_end prefetch padding (full ISA uploaded); real register_shader + real dylib + MTLLoadActionClear over all 5 real-app scenes; Metal viewport YSCALE=-h/2 orientation audit",
            uses_make=True,
        ),
        SuiteSpec(
            name="wave16-nm2-g2-coverage",
            group="native-metal",
            extra_groups=("render",),
            command=("make", "-j1", "test-wave16-nm2"),
            description=(
                "Wave 16 W16-NM2 (Item 266): G2 clears/sRGB/HDR/MRT3-4/vertex formats/T# breadth/"
                "compare samplers/limits, 1024-entry shader pool with safe LRU eviction & I-1/I-2/I-3"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="wave16-nm3-realapp-optin-telemetry",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-wave16-nm3"),
            description=(
                "Wave 16 W16-NM3 (Item 266): real-app opt-in telemetry, 13-bucket refusal histogram, "
                "mixed-CB exact masks, VMID-B color/sampled coherency & offline real-app probes"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="wave17-nm1-mixed-cb-coherency-blit",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-wave17-nm1"),
            description=(
                "Wave 17 W17-NM1 (Item 269): I-ALIGN color surface allocator, _g2NativeBuf linear blit, "
                "mixed Render G2 -> MEC blit whole-CB chain with internal-event ordering, overwrite-aware "
                "coherency recovery & real-app probes (offline gpu_calls=0)"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="wave17-nm2-g2-coverage-matrix",
            group="native-metal",
            extra_groups=("render",),
            command=("make", "-j1", "test-wave17-nm2"),
            description=(
                "Wave 17 W17-NM2 (Item 269): 8 fragment T# + 8 S# (512B Set-0 table), additive capture "
                "diagnostics (NVMTL_RENDER_G2_LOG=1), exact depth/color dims logging & 10-scene coverage probe"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="wave17-integration-cross-track",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-wave17-integration"),
            description=(
                "Wave 17 integration (Item 269): compare sampler forwarding, explicit-format T# + "
                "2D-array opt-in admission/default fail-closed, 8-texture capture loop & replaceRegion "
                "_g2NativeBuf CPU upload"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="wave18a-integration-cross-track",
            group="native-metal",
            extra_groups=("nmplugin", "render", "stage3-air-nir"),
            command=("make", "-j1", "check-wave18a"),
            description=(
                "Wave 18A integration (Item 270): G2 point-sprite POS format + 16B vfmt aux alignment, "
                "AIR static_init FC hand-off, GFX11 SW_64KB_Z_X tiled-depth sampled T# seam and "
                "fail-closed boundaries (strictly offline)"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="wave18b-nm1-multipass-clear",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-wave18b-multipass"),
            description=(
                "Wave 18B W18B-NM1 (Item 272): multipass G0 clear-prefix closure (SPI_BARYC_CNTL "
                "0x00020000), per-draw PS Set-0 table VA overrides, depth-RT dependency tracking and "
                "NVMTL_RENDER_G2_LOG=1 mp-refuse + fail-mask contracts (strictly offline)"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="wave18b-nm2-scenekit-contract",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-wave18b-scenekit"),
            description=(
                "Wave 18B W18B-NM2 (Item 272): SceneKit 1x sparse buffer remap breadth, per-draw "
                "texture/sampler snapshot + Set-0 table plan, refusal/texture-shape/shadow-compile "
                "diagnostics and commit-site multipass attribution (strictly offline)"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="wave18b-nm3-fc-hardening",
            group="native-metal",
            extra_groups=("stage3-air-nir", "render"),
            command=("make", "-j1", "test-wave18b-fc"),
            description=(
                "Wave 18B W18B-NM3 (Item 272): FC graduation hardening, G1/G2 gate parity "
                "(PHASE15=1 + FC=0 fail-closed), unsupported FC type pre-dlopen refusal and offline "
                "FC matrix (strictly offline)"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="wave18b-integration-cross-track",
            group="native-metal",
            extra_groups=("nmplugin", "render", "stage3-air-nir"),
            command=("make", "-j1", "check-wave18b"),
            description=(
                "Wave 18B integration (Item 272): combined runtime + multipass + G2 cross-track seams "
                "(3-pass clear-prefix chain with depth-RT edge, 7-draw per-draw Set-0 table VAs across "
                "a pipeline switch, 4B-aligned PS buffer BDA validator fix, mp-refuse attribution and "
                "FC gate parity; strictly offline)"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="wave18c-nm1-compile-fc",
            group="native-metal",
            extra_groups=("nmplugin", "stage3-air-nir"),
            command=("make", "-j1", "test-wave18c-nm1"),
            description=(
                "Wave 18C W18C-NM1 (Item 273): shared GFX11 1x SPI_BARYC_CNTL whitelist, metadata-aware "
                "live-argument texture scan (unused cube skipped, live 2d-array/depth2d/cube fail-closed) "
                "and NVMTL_AIR_COMPILER_FC default-ON graduation with exact FC=0 kill-switch "
                "(GFX_TEX_EXT stays default-OFF; strictly offline)"
            ),
            uses_make=True,
            timeout_s=900,
        ),
        SuiteSpec(
            name="wave18c-nm2-g2-texture-baryc",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-wave18c-nm2"),
            description=(
                "Wave 18C W18C-NM2 (Item 273): G2/G1 runtime + G2 IB/multipass SPI_BARYC_CNTL 1x "
                "whitelist, texture-view fail-closed guard, 2DArray multi-slice CPU upload and expanded "
                "T#/binding-count/per-slot diagnostics (strictly offline)"
            ),
            uses_make=True,
            timeout_s=600,
        ),
        SuiteSpec(
            name="wave18c-nm3-coherency-diag",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-wave18c-nm3"),
            description=(
                "Wave 18C W18C-NM3 (Item 273): clean native release restores BOTH_CLEAN, conservative "
                "RADV read-only/write plane classification, full-plane CPU upload desync clear, "
                "multipass SPI_BARYC_CNTL 1x whitelist, mp-refuse skip reason and bounded diagnostics "
                "(strictly offline)"
            ),
            uses_make=True,
            timeout_s=600,
        ),
        SuiteSpec(
            name="wave18c-integration-cross-track",
            group="native-metal",
            extra_groups=("nmplugin", "render", "stage3-air-nir"),
            command=("make", "-j1", "check-wave18c"),
            description=(
                "Wave 18C integration (Item 273): combined NM1/NM2/NM3 seams (shared BARYC whitelist "
                "agreement across layout/runtime/G2/multipass validators, NM1 compile -> NM2 runtime/T# "
                "2DArray RGBA32Float -> NM3 coherency lifecycle, NVMTLObjects.m mark_read/mark_write and "
                "full-plane upload wiring, FC graduation and 4x MSAA fail-closed invariants; strictly "
                "offline)"
            ),
            uses_make=True,
            timeout_s=900,
        ),
        SuiteSpec(
            name="item291-scenekit-pixel-diff",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-item291-scenekit-pixel-diff"),
            description=(
                "Item 291: SceneKit 1x live snapshot PNG export (explicit live-only --snapshot-out, "
                "offline gpu_calls=0) and deterministic CPU-only RADV-control pixel diff "
                "(exact/within/over tolerance, dimensions/format mismatch, malformed PNG); strictly offline"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="item292-scenekit-texture-blockers",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-item292-scenekit-texture-blockers"),
            description=(
                "Item 292: SceneKit commonprofile sampled-texture blocker — deferred unused-slot shape "
                "resolution and Set-0 pruning, live-slot UNSUPPORTED_TEXTURE/non2d_or_mip_tex fail-closed, "
                "GFX_TEX_EXT exact-1 default-OFF, frozen invariants; C model tests in render-native-g2; "
                "strictly offline"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="item293-unused-texture-liveness",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-item293-unused-texture-liveness"),
            description=(
                "Item 293: unused bound sampled-texture native buffers excluded from G2 commit acquisition "
                "and sampled-surface usage (live declared textures/attachments remain live; unknown AIR "
                "texture metadata and no-draw captures fail closed); frozen invariants; C model tests in "
                "render-native-g2; strictly offline"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="item294-binding-capture-diag",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-item294-binding-capture-diag"),
            description=(
                "Item 294: capture-only bounded NVMTL_RENDER_G2_LOG VS/PS buffer-binding diagnostic "
                "(stage/slot/metal_index/offset/size/storage only; no raw VA/pointer/object identity; "
                "live/unused/undeclared/missing/malformed fail-closed; default-OFF gate); frozen invariants; "
                "C model tests in render-native-g2; strictly offline"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="item295-ibo-binding-capture",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-item295-ibo-binding-capture"),
            description=(
                "Item 295: additive bounded indexed-draw IBO binding rows in the capture-only "
                "NVMTL_RENDER_G2_LOG diagnostic (offset/size/storage/state=indexed|unknown, same exact gate "
                "and 64-line bound, unknown/indirect fail-closed, read-only); frozen invariants; C model "
                "tests in render-native-g2; strictly offline"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="item296-next-scenekit-blocker",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-item296-next-scenekit-blocker"),
            description=(
                "Item 296: post-Item-295 SceneKit 1x blocker audit — SceneKit commonprofile-shaped VS/PS/IBO "
                "diagnostic rows complete in the CPU model, synthetic probe 1B-1E gap documented, staged "
                "capture-only plan, frozen gates/4x MSAA/kKextBuild=36; C model tests in render-native-g2; "
                "strictly offline"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="item297-g2-probe-timeout",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-item297-g2-probe-timeout"),
            description=(
                "Item 297: native-render G2 Metal probe bounded --timeout-ms command-buffer wait "
                "(default 2000 ms, range 1..10000, fail-closed exit 5 abort, no waitUntilCompleted), "
                "CPU-only bounded-wait self-tests, unchanged offline/refusal/gate defaults; strictly offline"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="item298-scenekit-synthetic-cases",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-item298-scenekit-synthetic-cases"),
            description=(
                "Item 298: CPU-only synthetic SceneKit 1x cases 1A-1E — Private/Managed VBO/IBO offsets and "
                "gate independence, bounded indexed IBO rows, 4x MSAA 0x400/0x800 fail-closed, 2DArray layer "
                "gate, synthetic dimensions clearly marked, frozen gates/kKextBuild=36; C model tests in "
                "render-native-g2; strictly offline"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="item303-air-decode-bitstream",
            group="native-metal",
            extra_groups=("nmplugin", "render", "stage3-air-nir"),
            command=("make", "-j1", "test-item303-air-decode-bitstream"),
            description=(
                "Item 303: original pure-C LLVM-free AIR bitcode container/wrapper + bitstream "
                "record traversal boundary with hand-authored CPU fixtures (no semantic AIR decode, "
                "no text output, no runtime wiring), structured fail-closed unsupported-record rejection, "
                "bounded malformed/truncated/oversize/limit tests, static symbol audit, unchanged "
                "gate/defaults/cache namespace; strictly offline"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="item303-air-decode-semantic",
            group="native-metal",
            extra_groups=("nmplugin", "render", "stage3-air-nir"),
            command=("make", "-j1", "test-item303-air-decode-semantic"),
            description=(
                "Item 303 2C: minimal version-2 original C semantic subset (typed function signature, "
                "constants, single-block return, AIR entry metadata) with hand-authored binary fixtures, "
                "structured invalid-reference/unknown-record/limit/malformed refusals including explicit "
                "matrix-unroll rejection, canonical subset text, static symbol audit; gate unwired, "
                "cache/defaults/legacy unchanged; strictly offline"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="item316-air-real-decode",
            group="native-metal",
            extra_groups=("nmplugin", "render", "stage3-air-nir"),
            command=("make", "-j1", "test-item316-air-real-decode"),
            description=(
                "Item 316: opt-in real f32/vector constant-return VS/PS semantic decode in the original "
                "pure-C AIR decoder (nvmtl_air_decode_semantic_ex FLOAT_VECTOR flag; old 2C API unchanged), "
                "hand-authored bitcode fixtures -> exact float/vector canonical text (absolute aggregate IDs, "
                "CST_CODE_DATA vectors) -> metadata consumers, and real libnullarc_air_nir CPU frontend/loader "
                "NIR/ACO compile compared against independently written golden text/ISA/ABI (constant color PS, "
                "position VS, fixed-ID VS, buffer binding, zeroinitializer) when MESA_DIR/MESA_BUILD are set; "
                "Metal compiler absent so no genuine AIR binary is committed; "
                "no LLVM/Vulkan/RADV, decoder unwired, gate/cache a1 unchanged; strictly offline"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="item302-native-g2-dependency-stage1",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-item302-native-g2-dependency-stage1"),
            description=(
                "Item 302 / Item 301 PR1: default-OFF exact-'1' NVMTL_RENDER_G2_STANDALONE pure-C gate "
                "contract (unwired; existing G2/RADV snapshots unchanged, critical processes refused, not "
                "auto-enabled), CPU-only known RADV/translator/libLLVM source anchor audit + standalone core "
                "TUs/build recipe audit; C model tests in render-native-g2; strictly offline"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="item309-g2-stage3b",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-item309-g2-stage3b"),
            description=(
                "Item 309 stage 3B: production G2 runtime adapter from actual captured descriptor + "
                "Graphics ABI v2 AIR metadata producer structs into the checked pipeline-shape/backend-ops "
                "boundary with in-tree value-copy store adapter; CPU fixtures, differential parity vs "
                "existing G2 classifier/emitter/runtime CPU path, missing-metadata/4x MSAA zero-callback "
                "rejects, isolated source/symbol/dependency audit; unwired default-OFF/standalone gates "
                "unchanged; strictly offline"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="item315-g2-stage3c",
            group="native-metal",
            extra_groups=("nmplugin", "render"),
            command=("make", "-j1", "test-item315-g2-stage3c"),
            description=(
                "Item 315 stage 3C: wired production G2 runtime preflight + draw/pass integration of the "
                "stage 3A/3B shape contracts and contextual shape->FB mapper; fresh per-draw adapter commit "
                "from real captured producers -> committed shape-driven construction; CPU-only packet parity "
                "vs committed-shape reference, state/pipeline switches, indexed/multiple draws and passes, "
                "MSAA/resolve gates, nulls/later-draw failure before submit, plugin/test build wiring, "
                "scoped audit checks; strictly offline"
            ),
            uses_make=True,
        ),
        # -------------------------------------------------------------------
        # Group: render (Native Render G0/G0.5/G1/G2 & Display offline suites)
        # -------------------------------------------------------------------
        SuiteSpec(
            name="render-compile-checks",
            group="render",
            extra_groups=("native-metal",),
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
            extra_groups=("native-metal",),
            command=("make", "-j1", "test-native-render-g0", "test-native-render-g05"),
            description="Native Render G0 & G0.5 offline suites and live-refusal gate",
            uses_make=True,
        ),
        SuiteSpec(
            name="render-native-g1",
            group="render",
            extra_groups=("native-metal",),
            command=(
                "make",
                "-j1",
                "check-native-render-g1-plan-compile",
                "test-native-render-g1-plan",
                "check-native-render-g1-runtime-compile",
                "test-native-render-g1-runtime",
                "check-native-render-g1-compositor-compile",
                "test-native-render-g1-compositor",
                "test-metal-native-render-g1-compositor-probe",
                "check-native-iosurface-vmidb-compile",
                "test-native-iosurface-vmidb-shadowdiff",
            ),
            description="Native Render G1 plan, runtime, compositor/shadow-diff & probe offline suites",
            uses_make=True,
        ),
        SuiteSpec(
            name="render-native-g2",
            group="render",
            extra_groups=("native-metal",),
            command=(
                "make",
                "-j1",
                "check-native-render-p10-3b-compile",
                "test-native-render-g2",
                "test-native-render-g2-probe",
                "test-native-render-g2-runtime",
                "test-metal-native-render-g2-probe",
                "test-wave10-nm1-g2-vdesc",
                "test-native-render-p10-3b",
            ),
            description="Native Render G2 graphics pipeline, probe, runtime & P10-3b closure/multipass/present suites",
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
        # Group: winsys (Darwin RADV winsys + resilience/hang diagnostics, PR #137)
        # -------------------------------------------------------------------
        SuiteSpec(
            name="winsys-compile-and-resilience",
            group="winsys",
            command=(
                "make",
                "-j1",
                "check-winsys-compile",
                "test-winsys-resilience-hang-diag",
            ),
            description="RADV winsys compile check + context resilience / GPU hang diagnostics suite",
            uses_make=True,
        ),
        # -------------------------------------------------------------------
        # Group: vcn (VCN 4.0.2, VideoToolbox & browser media offline suites)
        # -------------------------------------------------------------------
        SuiteSpec(
            name="vcn-core-offline",
            group="vcn",
            command=("make", "-j1", "test-vcn"),
            description=(
                "VCN 4.0.2 decoder/encoder/ring/VM offline C++ suites "
                "(incl. PR #139 test_phx_av1_vp9_hardening)"
            ),
            uses_make=True,
            timeout_s=600,
        ),
        SuiteSpec(
            name="vcn-vt-offline",
            group="vcn",
            command=("make", "-j1", "test-vt"),
            description="libphxvcnvt Darwin VideoToolbox offline & fail-closed suites",
            uses_make=True,
            timeout_s=900,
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
            timeout_s=420,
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
                    "'tests/test_build_release_bundle.py', "
                    "'tests/test_nullarc_compat_matrix.py', "
                    "'tests/test_nullarc_bench_dashboard.py', "
                    "'tests/test_p12_ws_hotpath_ab.py', "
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
            name="security-wave6-staging",
            group="security",
            command=("make", "-j1", "test-wave6-staging"),
            description=(
                "Wave 6 staging checker unit suite + verify_wave6_staging.py "
                "synthetic-fixture dry-run self-check (offline, zero mutations)"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="security-wave7-staging",
            group="security",
            command=("make", "-j1", "test-wave7-staging"),
            description=(
                "Wave 7 staging checker unit suite + verify_wave7_staging.py --self-test "
                "(offline synthetic userland/full trees + failure injection, zero mutations)"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="security-sdma6-gfxoff-soak",
            group="security",
            command=("make", "-j1", "test-gfxoff-sdma0"),
            # This ASan/UBSan soak (SDMA6 recovery + SMU13 EDC_GFX + phx_gfxoff_soak) runs ~260 s warm on an
            # x86_64 host, so the 180 s default timeout always expired before it finished.
            timeout_s=600,
            description=(
                "SDMA6 stop/resume/recovery ASan/UBSan suite, GFXOFF state-machine tests, "
                "Wave 9A SMU13 EDC_GFX transient/sustained policy + idle-power A/B report + "
                "live key probe, and phx_gfxoff_soak.sh CPPC_EPP=160/128/64 fail-closed tests"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="security-phx-sysctl-oid-capacity",
            group="security",
            command=("make", "-j1", "test-sysctl-oid-capacity"),
            description=(
                "PhxBringup v2 sysctl OID-capacity regression (KI-11 / W8-K1 / Wave 9A: "
                "139 registered rows <= kMaxSysctlOids=256, 7 PM power-limit/STAPM + 5 SMU13 throttler-diag "
                "OIDs present, kKextBuild=36)"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="security-phx-pmf-acpi-guard",
            group="security",
            command=("make", "-j1", "test-phx-pmf"),
            description=(
                "Item 245 runtime native ACPI PMF guard: PhxPmfCore ASan/UBSan unit suite, "
                "phx-power-tune resident watch state machine, PM_GFX_MIN and PhxCPPC metadata"
            ),
            uses_make=True,
            timeout_s=420,
        ),
        SuiteSpec(
            name="security-native-telemetry",
            group="security",
            command=(py, "-B", "tests/test_item251_native_telemetry.py"),
            description=(
                "Item 251 native driver telemetry compatibility: PhxAccel PerformanceStatistics "
                "In use system memory + iogpu.wired_limit_mb + AppUsage/accumulatedGPUTime schema "
                "and SMCPhxSensor TG0D/TG0P/PCPG registration, 0-wrmsr contract"
            ),
            uses_make=False,
        ),
        SuiteSpec(
            name="security-smcphx-fan-rpm",
            group="security",
            command=(py, "-B", "tests/test_smcphx_fan.py"),
            description=(
                "Item 252 read-only ThinkBook EC fan RPM: Stats v3.1.5 FNum/F<i>Ac/F<i>ID fan key "
                "schema, fpe2/flt/{fds parity, WMAE getter request, sentinel/clamp, fail-closed and "
                "0-wrmsr read-only contract"
            ),
            uses_make=False,
        ),
        SuiteSpec(
            name="privacy-audit",
            group="security",
            extra_groups=("privacy",),
            command=(py, "-B", ".github/scripts/privacy_audit.py"),
            description="Repository-wide privacy & IP leak gate (must report 0 violations)",
            uses_make=False,
        ),
        # -------------------------------------------------------------------
        # Item 210 (P13-E): upstream Issue #63/#57 res2/nvlog hardening
        # -------------------------------------------------------------------
        SuiteSpec(
            name="nmplugin-res2-nvlog-hardening",
            group="nmplugin",
            command=(
                "make",
                "-j1",
                "test-nmplugin-res2-guard",
                "test-nmplugin-nvlog-stack",
                "test-phoenix-surface-visibility-probe",
            ),
            description="Item 210 res2 budget/eviction/drain guard ASan suite, nvlog 64 KiB stack test & offline surface-visibility probe",
            uses_make=True,
        ),
        # -------------------------------------------------------------------
        # Item 317: standalone AIR cold/warm byte-to-text gateway (offline only)
        # -------------------------------------------------------------------
        SuiteSpec(
            name="item317-air-cache-gateway",
            group="native-metal",
            extra_groups=("nmplugin", "stage3-air-nir"),
            command=("make", "-j1", "test-item317-air-cache-gateway"),
            description=(
                "Item 317/318: versioned AIR cold/warm byte-to-text gateway over the original semantic "
                "decoder; isolated air-cache-gateway-v2 namespace with source/stage/entry/decoder/options "
                "identity binding, bounded NVC1 records + atomic writes, tamper/swap/truncation/oversize/"
                "concurrent/unwritable/legacy-isolation tests, warm-hit decoder bypass proof, nm/otool/import/"
                "link audit, optional real Mesa CPU frontend parity; production wiring is scoped through "
                "NVMTL_AIR_STRICT in item318; strictly offline"
            ),
            uses_make=True,
        ),
        # -------------------------------------------------------------------
        # Item 318: production opt-in strict LLVM-free AIR loader + gateway v2
        # -------------------------------------------------------------------
        SuiteSpec(
            name="item318-air-strict-loader",
            group="native-metal",
            extra_groups=("nmplugin", "stage3-air-nir"),
            command=("make", "-j1", "test-item318-air-strict-loader"),
            description=(
                "Item 318: opt-in NVMTL_AIR_STRICT production AIR loader path through the pure-C strict "
                "loader and gateway v2 (FLOAT_VECTOR constant VS/PS + existing compute, strict metadata "
                "guards, isolated air-cache-gateway-v2, revision bump), legacy cache/default/standalone "
                "gates unchanged; forbidden-call counters on cold/warm/corrupt/missing-dependency/"
                "unsupported inputs, minimal nm/otool dependency audit, optional real Mesa CPU NIR/ACO "
                "text/ISA/ABI parity; strictly offline"
            ),
            uses_make=True,
        ),
        # -------------------------------------------------------------------
        # Item 323: strict native Metal AIR compute pipeline + offline capture
        # -------------------------------------------------------------------
        SuiteSpec(
            name="item323-air-compute-capture",
            group="native-metal",
            extra_groups=("nmplugin", "stage3-air-nir"),
            command=("make", "-j1", "test-item323-air-compute-capture"),
            description=(
                "Item 323: gateway v3 BUFFER_OPS uint buffer read/add/write subset + isolated "
                "air-cache-gateway-v3 cache, strict compile NVSC v2, pure-C strict compute "
                "pipeline/capture ABI/ISA/bindings/resource-lifetime/bounds validation through real "
                "native dispatch preparation and PM4 packet-walk gate (offline capture only, no GPU "
                "submission), Objective-C strict pipeline/encoder/commit wiring audit, forbidden-call "
                "probes, optional real Mesa CPU NIR/ACO release/debug parity; strictly offline"
            ),
            uses_make=True,
        ),
        # -------------------------------------------------------------------
        # Item 323: macOS CPU-only production Objective-C integration
        # -------------------------------------------------------------------
        SuiteSpec(
            name="item323-air-objc-integration",
            group="native-metal",
            extra_groups=("nmplugin", "stage3-air-nir"),
            command=("make", "-j1", "test-item323-objc-integration"),
            description=(
                "Item 323: macOS CPU-only production NVMTLDevice.m Objective-C integration in strict "
                "NVMTL_AIR_STRICT=1 mode (library load, function, compute PSO, host buffer, encoder "
                "binding/dispatch, endEncoding, commit refusal/status/errors/callbacks, missing/OOB/"
                "lifetime/order negatives; instrumented dlopen/dlsym/spawn boundary proves no LLVM/"
                "air-opt/legacy translator/Vulkan/RADV fallback and no GPU submission); real Mesa "
                "frontend when MESA_DIR is set, deterministic external-frontend test double otherwise; "
                "strictly offline"
            ),
            uses_make=True,
        ),
        # -------------------------------------------------------------------
        # Item 324 / AIR 2J: real Apple AIR compute acceptance entry
        # -------------------------------------------------------------------
        SuiteSpec(
            name="item324-air-real-acceptance",
            group="native-metal",
            extra_groups=("nmplugin", "stage3-air-nir"),
            command=("make", "-j1", "test-item324-air-real-acceptance"),
            description=(
                "Item 324: explicit local real Apple AIR add_one acceptance entry, provenance "
                "manifest/compiler-recompile verification, container-vs-AIR-bitcode split "
                "(raw/wrapper/metallib), strict C/Mesa/2I-ObjC harness wiring audit, honest "
                "Metal-compiler unavailable probe, hand-authored-fixture/container/provenance "
                "negatives, strict C acceptance harness build+malformed fail-closed; no install, "
                "no LLVM/legacy backend, no GPU submission; strictly offline"
            ),
            uses_make=True,
        ),
        # -------------------------------------------------------------------
        # Item 325: strict native Metal AIR constant VS/PS render capture
        # -------------------------------------------------------------------
        SuiteSpec(
            name="item325-air-render-capture",
            group="native-metal",
            extra_groups=("nmplugin", "stage3-air-nir", "render"),
            command=("make", "-j1", "test-item325-air-render-capture"),
            description=(
                "Item 325: strict NVSC v2 constant VS/PS graphics metadata, pure-C strict render "
                "pipeline/capture validation over the GFX11 graphics layout contract and real G1 "
                "native render package preparation/CP packet-walk gate (single color attachment, "
                "single-sample, non-indexed triangle, pipeline preparation only, no valid pixels, "
                "no GPU submission), Objective-C strict render wiring/order audit, forbidden-call "
                "probes, optional real Mesa CPU NIR/ACO release/debug parity; strictly offline"
            ),
            uses_make=True,
        ),
        # -------------------------------------------------------------------
        # Item 325: macOS CPU-only production Objective-C render integration
        # -------------------------------------------------------------------
        SuiteSpec(
            name="item325-air-objc-integration",
            group="native-metal",
            extra_groups=("nmplugin", "stage3-air-nir", "render"),
            command=("make", "-j1", "test-item325-objc-integration"),
            description=(
                "Item 325: macOS CPU-only production NVMTLDevice.m Objective-C render integration "
                "in strict NVMTL_AIR_STRICT=1 mode (library load, constant VS/PS functions, render "
                "PSO, strict host render texture, render pass encoder/bindings/draw/endEncoding, "
                "commit refusal/status/errors/callbacks, invalid pass/binding/lifetime/order "
                "negatives; instrumented dlopen/dlsym/spawn boundary proves no LLVM/air-opt/legacy "
                "translator/Vulkan/RADV fallback and no GPU submission); real Mesa frontend when "
                "MESA_DIR is set, deterministic Graphics ABI v2 test double otherwise; strictly offline"
            ),
            uses_make=True,
        ),
        # -------------------------------------------------------------------
        # Item 326: strict native Metal AIR vertex-buffer triangle render capture
        # -------------------------------------------------------------------
        SuiteSpec(
            name="item326-air-render-capture",
            group="native-metal",
            extra_groups=("nmplugin", "stage3-air-nir", "render"),
            command=("make", "-j1", "test-item326-air-render-capture"),
            description=(
                "Item 326: strict gateway/decoder vertex_id-indexed float4 vertex-buffer VS + "
                "constant PS, NVSC v2 graphics metadata, pure-C render pipeline/capture "
                "vertex-buffer ABI/binding/lifetime/bounds/order validation and real G1 native "
                "render package preparation/CP packet-walk gate, independent CPU reference "
                "homogeneous/winding/coverage validation (CPU only, cannot prove GPU pixels), "
                "unsupported-semantics/cache-isolation negatives, Objective-C strict render "
                "wiring/order audit, forbidden-call probes, optional real Mesa CPU NIR/ACO "
                "release/debug parity; strictly offline, no GPU submission"
            ),
            uses_make=True,
        ),
        # -------------------------------------------------------------------
        # Item 326: macOS CPU-only production Objective-C render integration
        # -------------------------------------------------------------------
        SuiteSpec(
            name="item326-air-objc-integration",
            group="native-metal",
            extra_groups=("nmplugin", "stage3-air-nir", "render"),
            command=("make", "-j1", "test-item326-objc-integration"),
            description=(
                "Item 326: macOS CPU-only production NVMTLDevice.m Objective-C render integration "
                "in strict NVMTL_AIR_STRICT=1 mode (library load, vertex-buffer VS/constant PS "
                "functions, render PSO, strict host render texture/vertex buffer, render pass "
                "encoder/bindings/draw/endEncoding, commit refusal/status/errors/callbacks, "
                "unsupported semantics/bounds/lifetime/order negatives; CPU reference only, "
                "cannot prove GPU pixels; instrumented dlopen/dlsym/spawn boundary proves no "
                "LLVM/air-opt/legacy translator/Vulkan/RADV fallback and no GPU submission); "
                "real Mesa frontend when MESA_DIR is set, deterministic Graphics ABI v2 test "
                "double otherwise; strictly offline"
            ),
            uses_make=True,
        ),
        # -------------------------------------------------------------------
        # Item 327: strict native Metal AIR vertex-color interpolation
        # -------------------------------------------------------------------
        SuiteSpec(
            name="item327-air-render-capture",
            group="native-metal",
            extra_groups=("nmplugin", "stage3-air-nir", "render"),
            command=("make", "-j1", "test-item327-air-render-capture"),
            description=(
                "Item 327: strict decoder/gateway two-field struct return insertvalue "
                "vertex-color VS + perspective-center fragment input PS, NVSC v2 interpolated "
                "export/interpolation-slot/SPI/binding metadata, pure-C render pipeline/capture "
                "stage-interface/vertex-buffer ABI/lifetime/bounds/order validation and real G1 "
                "native render package preparation/CP packet-walk gate, independent CPU "
                "barycentric reference comparing decoded VS/PS semantics across multiple "
                "interior samples, color changes and varying w (CPU only, cannot prove GPU "
                "pixels), unsupported-interpolation/interface/bounds/cache-isolation negatives, "
                "zero-dependency audit, optional real Mesa CPU NIR/ACO release/debug parity; "
                "strictly offline, no GPU submission"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="item327-air-objc-integration",
            group="native-metal",
            extra_groups=("nmplugin", "stage3-air-nir", "render"),
            command=("make", "-j1", "test-item327-objc-integration"),
            description=(
                "Item 327: macOS CPU-only production NVMTLDevice.m Objective-C interpolated "
                "vertex-color render integration in strict NVMTL_AIR_STRICT=1 mode (library "
                "load, VS/PS functions, render PSO, interface-mismatch PSO refusal, strict host "
                "render texture/96-byte vertex buffer, render pass encoder/bindings/draw/"
                "endEncoding, commit refusal/status/errors/callbacks, unsupported interpolation/"
                "bounds/lifetime/order negatives; CPU barycentric reference only, cannot prove "
                "GPU pixels; zero-dependency audit plus instrumented dlopen/dlsym/spawn and "
                "loaded-image isolation proves no LLVM/air-opt/metal2vulkan/Vulkan/Turnip/legacy "
                "translator fallback and no GPU submission); real Mesa frontend when MESA_DIR is "
                "set, deterministic Graphics ABI v2 test double otherwise; strictly offline"
            ),
            uses_make=True,
        ),
        SuiteSpec(
            name="item327-zero-deps-audit",
            group="native-metal",
            extra_groups=("nmplugin", "stage3-air-nir", "render", "security"),
            command=("make", "-j1", "audit-strict-air-zero-deps"),
            description=(
                "Item 327: repeatable strict AIR zero-dependency audit with self-test negatives; "
                "rejects metal2vulkan/Vulkan/Turnip/libLLVM links, symbols, strings and strict-"
                "path source references; reports shared driver legacy anchors honestly without "
                "claiming bundle-wide zero-anchor compliance"
            ),
            uses_make=True,
        ),
    ]


def build_sanitized_env(base_env: Optional[Dict[str, str]] = None) -> Dict[str, str]:
    """Return an offline-clean subprocess environment without live-host NVMTL overrides."""
    env = dict(os.environ if base_env is None else base_env)
    for key in STRIPPED_ENV_VARS:
        env.pop(key, None)
    env["NULLARC_OFFLINE_CI"] = "1"
    return env


def default_jobs() -> int:
    """Choose a useful parallel default without oversubscribing small hosts."""
    return min(8, max(4, (os.cpu_count() or 4) // 2))


def wrap_with_nice(command: Sequence[str], nice_level: int = 0) -> List[str]:
    """Prefix a command with nice only when a non-zero level was requested."""
    if nice_level == 0:
        return list(command)
    nice_bin = shutil.which("nice") or "/usr/bin/nice"
    return [nice_bin, "-n", str(nice_level), *command]


class ResourceLockManager:
    """Acquire independent suite resources in a stable order."""

    def __init__(self) -> None:
        self._locks: Dict[str, threading.Lock] = {}
        self._guard = threading.Lock()

    def _lock_for(self, key: str) -> threading.Lock:
        with self._guard:
            return self._locks.setdefault(key, threading.Lock())

    def acquire(self, keys: Sequence[str]) -> ExitStack:
        stack = ExitStack()
        for key in sorted(set(keys)):
            stack.enter_context(self._lock_for(key))
        return stack


def suite_resource_keys(suite: SuiteSpec) -> Tuple[str, ...]:
    """Return lock keys for shared outputs touched by a suite."""
    if not suite.uses_make:
        return ()
    targets: List[str] = []
    command_tokens: List[str] = list(suite.command)
    for index, token in enumerate(command_tokens):
        if token != "make" and not token.endswith("/make"):
            continue
        for candidate in command_tokens[index + 1 :]:
            try:
                nested = shlex.split(candidate) if index else [candidate]
            except ValueError:
                nested = [candidate]
            for nested_token in nested:
                if nested_token.startswith("-") or "=" in nested_token:
                    continue
                targets.append(nested_token)
    if suite.command and suite.command[0] == "make" and not targets:
        targets.extend(token for token in suite.command[1:] if not token.startswith("-") and "=" not in token)
    if any("make " in token for token in command_tokens):
        targets.append("build-directory")
    return tuple(f"make:{target}" for target in targets) or (f"suite:{suite.name}",)


# Approximate durations from recent clean offline runs. Keeping the hints in
# the runner makes the dispatch policy deterministic before any result exists.
SUITE_DURATION_HINTS: Dict[str, float] = {
    "wave18c-integration-cross-track": 740.0,
    "vcn-vt-offline": 495.0,
    "vcn-core-offline": 465.0,
    "security-phx-pmf-acpi-guard": 252.0,
    "security-sdma6-gfxoff-soak": 231.0,
    "wave18b-integration-cross-track": 137.0,
    "security-release-and-bench": 111.0,
    "vcn-browser-and-bundle": 110.0,
    "item323-air-objc-integration": 110.0,
    "item325-air-objc-integration": 107.0,
}


def suite_dispatch_order(suites: Sequence[SuiteSpec]) -> List[SuiteSpec]:
    """Return suites in LPT order, preserving catalog order for ties."""
    indexed = list(enumerate(suites))
    indexed.sort(key=lambda item: (-SUITE_DURATION_HINTS.get(item[1].name, 1.0), item[0]))
    return [suite for _, suite in indexed]


def validate_catalog_offline_only(suites: Sequence[SuiteSpec]) -> None:
    """Assert no suite spec contains live-GPU or host-mutating invocations."""
    for suite in suites:
        joined = " ".join(suite.command)
        for token in FORBIDDEN_TOKENS:
            if token in joined:
                raise ValueError(
                    f"Suite {suite.name!r} contains forbidden live/mutating token {token!r}"
                )
        for grp in suite_groups(suite):
            if grp not in VALID_GROUPS:
                raise ValueError(f"Suite {suite.name!r} references unknown group {grp!r}")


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
        selected = [s for s in catalog if any(g in wanted for g in suite_groups(s))]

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


def _kill_process_group(proc: subprocess.Popen[str]) -> None:
    """Kill a timed-out suite together with every descendant (no orphan compilers)."""
    try:
        os.killpg(proc.pid, signal.SIGKILL)
    except OSError:
        try:
            proc.kill()
        except OSError:
            pass


def execute_suite(
    suite: SuiteSpec,
    *,
    repo_root: Path = REPO_ROOT,
    timeout_s: int = 180,
    dry_run: bool = False,
    nice_level: int = 0,
    resource_locks: Optional[ResourceLockManager] = None,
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
            "groups": list(suite_groups(suite)),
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

    def _invoke() -> Dict[str, Any]:
        t0 = time.monotonic()
        try:
            proc = subprocess.Popen(
                wrapped,
                cwd=str(repo_root),
                env=run_env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                start_new_session=True,
            )
            try:
                stdout, stderr = proc.communicate(timeout=effective_timeout)
            except subprocess.TimeoutExpired:
                _kill_process_group(proc)
                try:
                    stdout, stderr = proc.communicate(timeout=5)
                except subprocess.TimeoutExpired:
                    stdout, stderr = "", ""
                raise subprocess.TimeoutExpired(
                    wrapped, effective_timeout, output=stdout, stderr=stderr
                )
            dt = round(time.monotonic() - t0, 3)
            combined = (stdout or "") + ("\n" + stderr if stderr else "")
            status = "PASS" if proc.returncode == 0 else "FAIL"
            return {
                "name": suite.name,
                "group": suite.group,
                "groups": list(suite_groups(suite)),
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
            out_s = exc.stdout if isinstance(exc.stdout, str) else ""
            err_s = exc.stderr if isinstance(exc.stderr, str) else ""
            return {
                "name": suite.name,
                "group": suite.group,
                "groups": list(suite_groups(suite)),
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
                "groups": list(suite_groups(suite)),
                "description": suite.description,
                "command": wrapped,
                "command_str": cmd_display,
                "status": "ERROR",
                "returncode": -1,
                "duration_s": dt,
                "timeout_s": effective_timeout,
                "output_tail": [str(exc)],
            }

    if suite.uses_make and resource_locks is not None:
        with resource_locks.acquire(suite_resource_keys(suite)):
            return _invoke()
    return _invoke()


def run_ci(
    suites: Sequence[SuiteSpec],
    *,
    repo_root: Path = REPO_ROOT,
    jobs: int = default_jobs(),
    timeout_s: int = 180,
    dry_run: bool = False,
    fail_fast: bool = False,
    nice_level: int = 0,
    on_result: Optional[Callable[[Dict[str, Any]], None]] = None,
) -> Dict[str, Any]:
    """Execute selected offline suites with bounded concurrency and return summary report."""
    validate_catalog_offline_only(suites)
    bounded_jobs = default_jobs() if int(jobs) <= 0 else max(1, int(jobs))
    t_start = time.monotonic()

    results_by_name: Dict[str, Dict[str, Any]] = {}
    resource_locks = ResourceLockManager()
    stop_event = threading.Event()

    dispatch_suites = suite_dispatch_order(suites)

    if dry_run or fail_fast or bounded_jobs == 1:
        for suite in dispatch_suites:
            if stop_event.is_set():
                results_by_name[suite.name] = {
                    "name": suite.name,
                    "group": suite.group,
                    "groups": list(suite_groups(suite)),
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
                resource_locks=resource_locks,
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
                    resource_locks=resource_locks,
                ): suite
                for suite in dispatch_suites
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
            f"(`priority {report['nice_level']}`, `--jobs {report['jobs']}`, "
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
        default=default_jobs(),
        help="Bounded worker concurrency (default: host-aware, 4-8 workers).",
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
        "--nice",
        type=int,
        default=0,
        metavar="LEVEL",
        help="Optional process nice level. Zero runs commands directly (default: 0).",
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
        nice_level=args.nice,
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
