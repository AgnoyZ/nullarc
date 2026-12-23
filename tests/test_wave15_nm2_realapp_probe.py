#!/usr/bin/env python3
"""Offline checks for tools/metal_native_realapp_e2e_probe.m (Wave 15 W15-NM2, Item 263 / 264).

Verifies the probe compiles, runs --self-test / --validate-source / --dry-run with gpu_calls=0,
refuses --live without --i-understand-live-gpu (exit 3, gpu_calls=0), and that the embedded MSL
shader sources and scene matrix cover the required real-app features. Never runs --live.

Regression guards for the Wave 15 Stage S2B Gate S2-2 probe fix:
  - `rap_pipeline` no longer concatenates the vertex and fragment MSL sources via
    `stringByAppendingString`; each shader compiles as its own `id<MTLLibrary>` so the repeated
    `struct VOut` never collides.
  - Metal creation errors are propagated (`NSError **err_out`) and surfaced with the exact stage,
    pipeline tag and `localizedDescription` (never `?`).
  - `rap_vertex` is 32-byte float4 pos + float4 color matched 1:1 by Float4 attributes 0/1.
  - Depth pipelines use a real MTLDepthStencilState and matching depth-bearing render passes.
  - Live path performs [rt getBytes:] readback and deterministic full-frame pixel verification.
  - When `xcrun -sdk macosx metal` is installed, all three embedded MSL sources are compiled
    offline with the Metal compiler (zero GPU calls) to prove zero syntax/redefinition errors.
"""
from __future__ import annotations

import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC = ROOT / "tools" / "metal_native_realapp_e2e_probe.m"
BIN = ROOT / "build" / "tools" / "metal_native_realapp_e2e_probe"


def run(*args: str) -> subprocess.CompletedProcess:
    return subprocess.run([str(BIN), *args], cwd=str(ROOT), capture_output=True, text=True, timeout=60)


def extract_msl(source_text: str, const_name: str) -> str:
    """Reassemble an embedded NSString literal (`static NSString *const NAME = @"" ... ;`)."""
    lines = source_text.splitlines()
    start = None
    for i, line in enumerate(lines):
        if re.search(rf"static NSString \*const {const_name}\s*=", line):
            start = i
            break
    if start is None:
        raise ValueError(f"missing embedded MSL source {const_name}")
    chunks: list[str] = []
    for line in lines[start:]:
        for lit in re.findall(r'"((?:[^"\\]|\\.)*)"', line):
            chunks.append(lit.encode("utf-8").decode("unicode_escape"))
        if line.rstrip().endswith('";'):
            break
    return "".join(chunks)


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

    # --- Regression guards for the Stage S2B Gate S2-2 fix ---
    if "stringByAppendingString" in src:
        failures.append("rap_pipeline must not concatenate MSL sources with stringByAppendingString")
    if "pipeline creation failed: ?" in src:
        failures.append("probe must not swallow NSError as '?'")
    for needle in (
        "NSError **err_out",
        "localizedDescription",
        "newLibraryWithSource",
        "rap_library(dev, kSourceVertex",
        "rap_library(dev, kSourceFragment",
        "rap_library(dev, kSourceFragmentAlt",
        "float pos[4]",
        "float color[4]",
        "MTLVertexFormatFloat4",
        "vd.attributes[1].offset = 16",
        "MTLCompareFunctionLessEqual",
        "depthWriteEnabled = YES",
        "newDepthStencilStateWithDescriptor",
        "setDepthStencilState",
        "MTLPixelFormatDepth32Float",
        "rp.depthAttachment.texture = c->depth",
        "MTLStorageModeShared",
        "rap_buffer_texture",
        "newBufferWithLength",
        "RAP_TEX_BPR",
        "getBytes:",
        "scene=%s status=%s",
        "summary: scenes=",
        "mismatched=",
        "MTLBlendFactorBlendColor",
    ):
        if needle not in src:
            failures.append(f"source missing Stage S2B regression guard token: {needle}")
    for forbidden in (
        "MTLVertexFormatFloat2",
        "vd.attributes[2]",
        "vd.attributes[3]",
    ):
        if forbidden in src:
            failures.append(f"source still carries stale vertex-descriptor layout: {forbidden}")

    # Each embedded MSL shader must be self-contained with exactly one struct VOut.
    shaders: dict[str, str] = {}
    for name in ("kSourceVertex", "kSourceFragment", "kSourceFragmentAlt"):
        try:
            msl = extract_msl(src, name)
        except ValueError as exc:
            failures.append(str(exc))
            continue
        shaders[name] = msl
        if msl.count("struct VOut") != 1:
            failures.append(f"{name}: expected exactly one struct VOut, found {msl.count('struct VOut')}")
        if "#include <metal_stdlib>" not in msl or "using namespace metal;" not in msl:
            failures.append(f"{name}: missing metal_stdlib preamble")
    if "vertex VOut realapp_vs" not in shaders.get("kSourceVertex", ""):
        failures.append("kSourceVertex missing realapp_vs")
    if "fragment float4 ui_color_fs" not in shaders.get("kSourceFragment", ""):
        failures.append("kSourceFragment missing ui_color_fs")
    if "fragment float4 multitex_fs" not in shaders.get("kSourceFragmentAlt", ""):
        failures.append("kSourceFragmentAlt missing multitex_fs")

    # Optional strictly-offline Metal compiler syntax check (no GPU calls).
    metal_bin = None
    if shutil.which("xcrun"):
        find = subprocess.run(["xcrun", "-sdk", "macosx", "--find", "metal"],
                              capture_output=True, text=True, timeout=30)
        if find.returncode == 0 and find.stdout.strip():
            metal_bin = find.stdout.strip()
    if metal_bin and len(shaders) == 3:
        for name, msl in shaders.items():
            comp = subprocess.run([metal_bin, "-x", "metal", "-c", "-", "-o", "/dev/null"],
                                  input=msl, capture_output=True, text=True, timeout=120)
            if comp.returncode != 0:
                failures.append(f"offline metal compile of {name} failed rc={comp.returncode} "
                                f"err={comp.stderr.strip()[:400]}")
    else:
        print("note: xcrun -sdk macosx metal unavailable; skipping offline MSL compiler check",
              file=sys.stderr)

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
    print("test_wave15_nm2_realapp_probe: OK (probe self-test/validate-source/dry-run/live-refusal, "
          "separate MSL libs, NSError propagation, aligned vertex layout, gpu_calls=0)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
