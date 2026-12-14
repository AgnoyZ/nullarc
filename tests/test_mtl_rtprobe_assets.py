#!/usr/bin/env python3
"""Offline asset checks for tools/rtprobe/mtl_rt_probe.m.

The live Metal ray-tracing probe needs the 780M and the Wave32 interlock; this
test only inspects its source and build wiring. No Metal device is created and
no GPU work happens.
"""
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RT = ROOT / "tools/rtprobe"
PROBE = RT / "mtl_rt_probe.m"
ANALYTIC = RT / "rtprobe_analytic.h"
BUILD = RT / "build.sh"
MAKEFILE = ROOT / "Makefile"

failures = 0


def check(name, ok, detail=""):
    global failures
    failures += 0 if ok else 1
    print(("ok   " if ok else "FAIL ") + name + ((" — " + detail) if detail and not ok else ""))


def main():
    probe = PROBE.read_text()
    analytic = ANALYTIC.read_text()
    build = BUILD.read_text()
    makefile = MAKEFILE.read_text()

    # The probe must use the same analytic reference and the same triangle/rays.
    for token in ('#include "rtprobe_analytic.h"', "rtprobe_ray_triangle",
                  "{-0.5f, -0.5f, 0.0f}", "{0.5f, -0.5f, 0.0f}", "{0.0f, 0.5f, 0.0f}",
                  "0.001f, 100.0f"):
        check(f"probe uses {token}", token in probe)

    # Metal ray-tracing API surface.
    for token in ("#include <metal_raytracing>", "metal::raytracing",
                  "intersector<triangle_data, instancing>", "acceleration_structure<instancing>",
                  "intersection_type::triangle", "triangle_barycentric_coord",
                  "MTLPrimitiveAccelerationStructureDescriptor",
                  "MTLInstanceAccelerationStructureDescriptor",
                  "MTLAccelerationStructureCommandEncoder",
                  "accelerationStructureCommandEncoder",
                  "buildAccelerationStructure:",
                  "scratchBufferOffset:"):
        check(f"probe uses {token}", token in probe)

    # Wave32 interlock: both variables, exact-token pin, no override.
    pin = "cswave" + "32"
    check("probe reads RADV_PERFTEST", 'getenv("RADV_PERFTEST")' in probe)
    check("probe reads NVMTL_COMPUTE_WAVE_SIZE", 'getenv("NVMTL_COMPUTE_WAVE_SIZE")' in probe)
    check("probe requires the pin token", ('"%s"' % pin) in probe and ("has_token(pt, \"%s\")" % pin) in probe)
    check("probe requires wave size 32", 'strcmp(ws, "32") != 0' in probe)
    check("probe has no unpinned override", "ALLOW_UNPINNED" not in probe and "allow-unpinned" not in probe)

    # Health counters and WindowServer identity, before and after.
    for c in ("debug.phx_hang_kills", "debug.phx_soft_resets", "debug.phx_uma_vram_faults",
              "debug.phxfb_zc_faults", "debug.phx_pm_errors"):
        check(f"probe reads {c}", c in probe)
    check("probe finds WindowServer via kinfo_proc", "<sys/sysctl.h>" in probe and "KERN_PROC_ALL" in probe
          and "kp_proc.p_comm" in probe and '"WindowServer"' in probe)
    check("probe aborts on a dirty counter", "REFUSED - %s is %lld before the run" in probe)
    check("probe fails on an increment", "increased %lld -> %lld" in probe)

    check("probe bounds the command-buffer wait", "commit_wait" in probe and "GPU wedged" in probe)
    # Build wiring.
    check("build.sh builds mtl_rt_probe", "mtl_rt_probe.m" in build and "mtl_rt_probe" in build)
    check("build.sh links Metal", "-framework Metal" in build)
    check("Makefile compiles mtl_rt_probe offline", "mtl_rt_probe.m" in makefile and "framework Metal" in makefile)
    check("Makefile exposes mtl-rtprobe and asset check",
          "mtl-rtprobe:" in makefile and "test-mtl-rtprobe-assets:" in makefile)

    # The analytic header is still the single CPU reference.
    check("analytic header keeps the (u,v) convention",
          "(1 - u - v) * v0 + u * v1 + v * v2" in analytic)

    print("test_mtl_rtprobe_assets: %s" % ("FAIL (%d)" % failures if failures else "OK"))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())