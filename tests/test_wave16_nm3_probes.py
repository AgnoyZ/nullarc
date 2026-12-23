#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Wave 16 W16-NM3 (Item 266) offline real-app probe checks.

Verifies the three real-app probes compile cleanly and pass every offline mode with gpu_calls=0:
  * tools/metal_native_realapp_e2e_probe.m  (extended: --windowed / --plain-rt, sRGB drawable,
    plain MTLStorageModePrivate RT + private D32F depth; links Metal + Foundation only via runtime
    CAMetalLayer class lookup — no QuartzCore link dependency),
  * tools/metal_realapp_mtkview_probe.m     (MTKView private depth + sRGB drawable + 3 pipelines),
  * tools/metal_realapp_scenekit_probe.m    (SceneKit 4x MSAA fail-closed documentation harness).

Never runs --live --i-understand-live-gpu; --live without the acknowledgement must exit 3 with
gpu_calls=0. Strictly offline.
"""
from __future__ import annotations

import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "build" / "tests" / "wave16_nm3_probes"
XCRUN = shutil.which("xcrun")
CLANG = shutil.which("clang") or "clang"


def compile_probe(src: str, exe: str, frameworks: list[str], failures: list[str]) -> pathlib.Path | None:
    OUT.mkdir(parents=True, exist_ok=True)
    out = OUT / exe
    prefix = [XCRUN, "clang"] if XCRUN else [CLANG]
    cmd = prefix + ["-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Werror"]
    for fw in frameworks:
        cmd += ["-framework", fw]
    cmd += [str(ROOT / src), "-o", str(out)]
    comp = subprocess.run(cmd, capture_output=True, text=True, timeout=240)
    if comp.returncode != 0:
        failures.append(f"{src} compile failed: {comp.stderr.strip()[:1200]}")
        return None
    return out


def run(exe: pathlib.Path, *args: str, timeout: int = 60) -> subprocess.CompletedProcess:
    return subprocess.run([str(exe), *args], cwd=str(ROOT), capture_output=True, text=True, timeout=timeout)


def check_offline(exe: pathlib.Path, name: str,
                  extra_dry: list[tuple[tuple[str, ...], list[tuple[str, ...]]]],
                  failures: list[str]) -> None:
    st = run(exe, "--self-test")
    if st.returncode != 0 or "failed=0" not in st.stdout or "gpu_calls=0" not in st.stdout:
        failures.append(f"{name} --self-test failed rc={st.returncode} out={st.stdout!r} err={st.stderr!r}")
    vs = run(exe, "--validate-source")
    if vs.returncode != 0 or "failed=0" not in vs.stdout or "gpu_calls=0" not in vs.stdout:
        failures.append(f"{name} --validate-source failed rc={vs.returncode} out={vs.stdout!r} err={vs.stderr!r}")
    dr = run(exe, "--dry-run")
    if dr.returncode != 0 or "gpu_calls=0" not in dr.stdout:
        failures.append(f"{name} --dry-run failed rc={dr.returncode} out={dr.stdout!r} err={dr.stderr!r}")
    for args, tokens in extra_dry:
        x = run(exe, "--dry-run", *args)
        if x.returncode != 0 or "gpu_calls=0" not in x.stdout:
            failures.append(f"{name} --dry-run {' '.join(args)} failed rc={x.returncode} out={x.stdout!r}")
        for tok in tokens:
            if not all(t in x.stdout for t in tok):
                failures.append(f"{name} --dry-run {' '.join(args)} missing tokens {tok}")
    live = run(exe, "--live")
    if live.returncode != 3 or "gpu_calls=0" not in live.stdout:
        failures.append(f"{name} --live without ack must exit 3 gpu_calls=0 (rc={live.returncode})")
    bad = run(exe, "--dry-run", "--frames", "0")
    if bad.returncode != 2:
        failures.append(f"{name} --frames 0 must exit 2 (rc={bad.returncode})")


def main() -> int:
    failures: list[str] = []

    realapp_src = "tools/metal_native_realapp_e2e_probe.m"
    mtk_src = "tools/metal_realapp_mtkview_probe.m"
    scn_src = "tools/metal_realapp_scenekit_probe.m"

    src_realapp = (ROOT / realapp_src).read_text(encoding="utf-8")
    for needle in (
        "CAMetalLayer", "nextDrawable", "presentDrawable:", "MTLStorageModePrivate",
        "MTLPixelFormatBGRA8Unorm_sRGB", "plain_private_rt_descriptor_valid",
        "rap_drawable_pixel_format", "plain_rt_fs", "run_live_plain_rt",
        "RAP_G2_FB_UNSUPPORTED_MSAA", "--windowed", "--plain-rt", "NSClassFromString(@\"CAMetalLayer\")",
    ):
        if needle not in src_realapp:
            failures.append(f"{realapp_src} missing windowed/plain-RT token: {needle}")
    if "#import <QuartzCore" in src_realapp or "#include <QuartzCore" in src_realapp:
        failures.append(f"{realapp_src} must not #import QuartzCore (links Metal+Foundation only)")

    src_mtk = (ROOT / mtk_src).read_text(encoding="utf-8")
    for needle in (
        "MTKView", "MTLStorageModePrivate", "MTLPixelFormatBGRA8Unorm_sRGB",
        "MTLPixelFormatDepth32Float", "drawInMTKView", "mtk_pipeline", "MTKP_G2_FB_UNSUPPORTED_MSAA",
        "gpu_calls=0", "i-understand-live-gpu",
    ):
        if needle not in src_mtk:
            failures.append(f"{mtk_src} missing token: {needle}")

    src_scn = (ROOT / scn_src).read_text(encoding="utf-8")
    for needle in (
        "SCNAntialiasingModeMultisampling4X", "SCNAntialiasingModeNone", "SCNRenderer",
        "SCNP_G2_FB_UNSUPPORTED_MSAA", "0x400", "fail_closed", "gpu_calls=0",
        "i-understand-live-gpu",
    ):
        if needle not in src_scn:
            failures.append(f"{scn_src} missing token: {needle}")

    realapp = compile_probe(realapp_src, "metal_native_realapp_e2e_probe",
                            ["Metal", "Foundation"], failures)
    if realapp:
        check_offline(realapp, "metal_native_realapp_e2e_probe",
                      extra_dry=[
                          (("--windowed",), [("windowed_plan:", "drawable_format=BGRA8Unorm_sRGB", "gpu_calls=0")]),
                          (("--plain-rt",), [("plain_private_rt_plan:", "storage=MTLStorageModePrivate", "msaa4x_mask=0x400")]),
                          (("--windowed", "--plain-rt"), [
                              ("windowed_plan:", "drawable_format=BGRA8Unorm_sRGB"),
                              ("plain_private_rt_plan:", "storage=MTLStorageModePrivate", "msaa4x_mask=0x400"),
                          ]),
                      ], failures=failures)
        for scene in ("ui_premul_stack", "ui_straight_alpha", "ui_additive_glow",
                      "multitex_quad", "mini3d_transformed", "multiframe_present"):
            dr = run(realapp, "--dry-run")
            if f"scene {scene} " not in dr.stdout:
                failures.append(f"realapp --dry-run missing scene {scene}")

    mtk = compile_probe(mtk_src, "metal_realapp_mtkview_probe",
                        ["Metal", "MetalKit", "AppKit", "QuartzCore", "Foundation"], failures)
    if mtk:
        check_offline(mtk, "metal_realapp_mtkview_probe",
                      extra_dry=[(("--frames", "3"), [
                          ("mtkview_plan:", "color_format=BGRA8Unorm_sRGB", "depth_format=Depth32Float",
                           "depth_storage=MTLStorageModePrivate", "msaa4x_mask=0x400")])],
                      failures=failures)

    scn = compile_probe(scn_src, "metal_realapp_scenekit_probe",
                        ["Metal", "SceneKit", "AppKit", "QuartzCore", "Foundation"], failures)
    if scn:
        check_offline(scn, "metal_realapp_scenekit_probe",
                      extra_dry=[(("--frames", "2"), [
                          ("aa_plan aa_none_1x", "expected_g2_mask=0x0", "native_eligible=1"),
                          ("aa_plan aa_msaa_4x", "expected_g2_mask=0x400", "native_eligible=0"),
                          ("msaa4x_policy:", "deferred_wave17")])],
                      failures=failures)

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("test_wave16_nm3_probes: OK (realapp --windowed/--plain-rt, MTKView private-depth/sRGB, "
          "SceneKit 4x MSAA fail-closed; all offline modes gpu_calls=0)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
