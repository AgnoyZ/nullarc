#!/usr/bin/env python3
"""Offline checks for tools/metal_native_realapp_e2e_probe.m (Wave 15 W15-NM2, Item 263).

Verifies the probe compiles, runs --self-test / --validate-source / --dry-run with gpu_calls=0,
refuses --live without --i-understand-live-gpu (exit 3, gpu_calls=0), and that the embedded MSL
shader sources and scene matrix cover the required real-app features. Never runs --live.
"""
from __future__ import annotations

import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC = ROOT / "tools" / "metal_native_realapp_e2e_probe.m"
BIN = ROOT / "build" / "tools" / "metal_native_realapp_e2e_probe"


def run(*args: str) -> subprocess.CompletedProcess:
    return subprocess.run([str(BIN), *args], cwd=str(ROOT), capture_output=True, text=True, timeout=60)


def main() -> int:
    failures: list[str] = []
    src = SRC.read_text()
    for needle in (
        "MTLBlendFactorBlendColor",
        "MTLBlendFactorSourceAlpha",
        "MTLBlendFactorOneMinusSourceAlpha",
        "setBlendColorRed",
        "setScissorRect",
        "setViewport",
        "setFragmentBytes",
        "setVertexBytes",
        "texture2d<float> t0 [[texture(0)]]",
        "texture2d<float> t1 [[texture(1)]]",
        "sampler s0 [[sampler(0)]]",
        "sampler s1 [[sampler(1)]]",
        "MTLColorWriteMaskRed",
        "MTLCullModeFront",
        "MTLCullModeBack",
        "MTLWindingClockwise",
        "MTLWindingCounterClockwise",
        "NVMTL_TELEMETRY_SUMMARY",
        "i-understand-live-gpu",
    ):
        if needle not in src:
            failures.append(f"source missing required probe feature: {needle}")

    st = run("--self-test")
    if st.returncode != 0 or "failed=0" not in st.stdout or "gpu_calls=0" not in st.stdout:
        failures.append(f"--self-test failed rc={st.returncode} out={st.stdout!r} err={st.stderr!r}")

    vs = run("--validate-source")
    if vs.returncode != 0 or "failed=0" not in vs.stdout or "gpu_calls=0" not in vs.stdout:
        failures.append(f"--validate-source failed rc={vs.returncode} out={vs.stdout!r}")

    dr = run("--dry-run")
    if dr.returncode != 0 or "gpu_calls=0" not in dr.stdout:
        failures.append(f"--dry-run failed rc={dr.returncode} out={dr.stdout!r}")
    for scene in ("ui_premul_stack", "ui_straight_alpha", "ui_additive_glow",
                  "multitex_quad", "mini3d_transformed", "multiframe_present"):
        if f"scene {scene} " not in dr.stdout:
            failures.append(f"--dry-run missing scene {scene}")

    live = run("--live")
    if live.returncode != 3 or "gpu_calls=0" not in live.stdout:
        failures.append(f"--live without ack must exit 3 with gpu_calls=0 (rc={live.returncode})")

    # Verify --frames validation rejects out-of-range values without touching Metal.
    bad = run("--dry-run", "--frames", "0")
    if bad.returncode != 2:
        failures.append(f"--frames 0 must exit 2 (rc={bad.returncode})")

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("test_wave15_nm2_realapp_probe: OK (probe self-test/validate-source/dry-run/live-refusal, gpu_calls=0)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
