#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Wave 17 W17-NM1 (Item 269) offline real-app probe checks.

Verifies the two modified probes compile cleanly and pass every offline mode with gpu_calls=0:
  * tools/metal_realapp_mtkview_probe.m   (sets view.autoResizeDrawable = NO before drawableSize and prints
    drawable_w/h vs depth_w/h so frame-1 dimension parity is observable),
  * tools/metal_native_realapp_e2e_probe.m (--windowed attaches the CAMetalLayer to a real NSWindow content
    view via runtime AppKit lookup so window_attached=1 native present is exercised; keeps Metal+Foundation
    link surface, no QuartzCore import).

Never runs --live --i-understand-live-gpu; --live without the acknowledgement must exit 3 with gpu_calls=0.
Strictly offline.
"""
from __future__ import annotations

import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "build" / "tests" / "wave17_nm1_probes"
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
        failures.append(f"{src} compile failed: {comp.stderr.strip()[:1400]}")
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

    src_realapp = (ROOT / realapp_src).read_text(encoding="utf-8")
    for needle in (
        "rap_attach_layer_to_window", "NSWindow", "setContentView:", "setWantsLayer:",
        "dlopen(\"/System/Library/Frameworks/AppKit.framework/AppKit\"",
        "CAMetalLayer", "nextDrawable", "presentDrawable:", "MTLStorageModePrivate",
        "MTLPixelFormatBGRA8Unorm_sRGB", "plain_private_rt_descriptor_valid",
        "rap_drawable_pixel_format", "plain_rt_fs", "run_live_plain_rt",
        "RAP_G2_FB_UNSUPPORTED_MSAA", "--windowed", "--plain-rt", "NSClassFromString(@\"CAMetalLayer\")",
    ):
        if needle not in src_realapp:
            failures.append(f"{realapp_src} missing windowed/plain-RT token: {needle}")
    if "#import <QuartzCore" in src_realapp or "#include <QuartzCore" in src_realapp:
        failures.append(f"{realapp_src} must not #import QuartzCore (links Metal+Foundation only)")
    if "#import <AppKit" in src_realapp or "#include <AppKit" in src_realapp:
        failures.append(f"{realapp_src} must resolve AppKit at live time only (no link dependency)")
    # Wave 17B (Item 269) A2 probe fixes: borderless NSWindow (styleMask 0, not Titled 1) and AppKit dlopen
    # before CAMetalLayer is realized.
    if "rect, (NSUInteger)0 /* NSWindowStyleMaskBorderless" not in src_realapp:
        failures.append(f"{realapp_src} must pass NSWindowStyleMaskBorderless (0) to initWithContentRect:")
    if "(NSUInteger)1 /* NSWindowStyleMaskBorderless" in src_realapp:
        failures.append(f"{realapp_src} still passes the titled styleMask 1 for the borderless window")
    try:
        layer_fn = src_realapp.index("static id rap_cametal_layer_new(void)")
        layer_end = src_realapp.index("\n}", layer_fn)
        layer_body = src_realapp[layer_fn:layer_end]
        ak = layer_body.index('dlopen("/System/Library/Frameworks/AppKit.framework/AppKit"')
        cls = layer_body.index('NSClassFromString(@"CAMetalLayer")')
        if not ak < cls:
            failures.append(f"{realapp_src} must dlopen AppKit before NSClassFromString(@\"CAMetalLayer\")")
    except ValueError:
        failures.append(f"{realapp_src} rap_cametal_layer_new must dlopen AppKit and resolve CAMetalLayer")
    # The AppKit dlopen/NSWindow attach must be called only inside the live windowed layer setup.
    attach_call = src_realapp.index("if (!rap_attach_layer_to_window(layer))")
    live_fn = src_realapp.index("static int run_live_plain_rt(")
    if attach_call < live_fn:
        failures.append(f"{realapp_src} window attach call is not inside the live windowed path")

    src_mtk = (ROOT / mtk_src).read_text(encoding="utf-8")
    for needle in (
        "MTKView", "MTLStorageModePrivate", "MTLPixelFormatBGRA8Unorm_sRGB",
        "MTLPixelFormatDepth32Float", "drawInMTKView", "mtk_pipeline", "MTKP_G2_FB_UNSUPPORTED_MSAA",
        "gpu_calls=0", "i-understand-live-gpu",
        "view.autoResizeDrawable = NO;",
        "drawable_w=%lu drawable_h=%lu depth_w=%lu depth_h=%lu",
    ):
        if needle not in src_mtk:
            failures.append(f"{mtk_src} missing token: {needle}")
    if src_mtk.index("view.autoResizeDrawable = NO;") > src_mtk.index("view.drawableSize = CGSizeMake((CGFloat)MTKP_DIM"):
        failures.append(f"{mtk_src} autoResizeDrawable must be disabled before setting drawableSize")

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

    mtk = compile_probe(mtk_src, "metal_realapp_mtkview_probe",
                        ["Metal", "MetalKit", "AppKit", "QuartzCore", "Foundation"], failures)
    if mtk:
        check_offline(mtk, "metal_realapp_mtkview_probe",
                      extra_dry=[(("--frames", "3"), [
                          ("mtkview_plan:", "color_format=BGRA8Unorm_sRGB", "depth_format=Depth32Float",
                           "depth_storage=MTLStorageModePrivate", "msaa4x_mask=0x400")])],
                      failures=failures)

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("test_wave17_nm1_probes: OK (MTKView autoResizeDrawable=NO + drawable/depth parity log, "
          "realapp --windowed NSWindow attach; all offline modes gpu_calls=0)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
