#!/usr/bin/env python3
"""Offline asset checks for tools/ai/phx_mtl_audit.m.

The probe itself only runs on the live 780M under the Wave32 interlock; this
test inspects the source and build wiring. No Metal device is created.
"""
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PROBE = ROOT / "tools/ai/phx_mtl_audit.m"
MAKEFILE = ROOT / "Makefile"
AI_README = ROOT / "tools/ai/README.md"

failures = 0


def check(name, ok, detail=""):
    global failures
    failures += 0 if ok else 1
    print(("ok   " if ok else "FAIL ") + name + ((" — " + detail) if detail and not ok else ""))


def main():
    text = PROBE.read_text()
    makefile = MAKEFILE.read_text()
    pin = "cswave" + "32"

    for token in ("<Metal/Metal.h>", "<MetalPerformanceShaders/MetalPerformanceShaders.h>",
                  "MPSMatrixMultiplication", "encodeToCommandBuffer:", "leftMatrix:", "resultMatrix:",
                  "thread_index_in_simdgroup", "SubgroupLocalInvocationId"):
        check(f"probe uses {token}", token in text)

    check("probe reads RADV_PERFTEST", 'getenv("RADV_PERFTEST")' in text)
    check("probe reads NVMTL_COMPUTE_WAVE_SIZE", 'getenv("NVMTL_COMPUTE_WAVE_SIZE")' in text)
    check("probe requires the pin token", ('"%s"' % pin) in text and ("has_token(pt, \"%s\")" % pin) in text)
    check("probe requires wave size 32", 'strcmp(ws, "32") != 0' in text)
    check("probe has no override", "ALLOW_UNPINNED" not in text and "allow-unpinned" not in text)
    for c in ("debug.phx_hang_kills", "debug.phx_soft_resets", "debug.phx_uma_vram_faults",
              "debug.phxfb_zc_faults", "debug.phx_pm_errors"):
        check(f"probe reads {c}", c in text)
    check("probe refuses a dirty counter", "REFUSED - %s is %lld" in text)
    check("probe fails on an increment", "increased %lld -> %lld" in text)
    check("probe keeps --api GPU-free", "API-ONLY (no pipeline created, no GPU work)" in text)
    check("probe zero-fills sysctl output before writing", "uint64_t raw = 0;" in text
          and "v[i] = 0;" in text)
    check("probe narrows 32-bit int counters", "n == sizeof(int32_t)" in text
          and "memcpy(&v32, &raw, sizeof v32)" in text
          and "(long long)v32" in text)
    check("probe decodes 64-bit int counters", "n == sizeof(int64_t)" in text
          and "memcpy(&v64, &raw, sizeof v64)" in text)
    check("probe treats unexpected counter widths as errors", "n == sizeof(int32_t)" in text
          and "n == sizeof(int64_t)" in text and "all = 0;" in text)

    check("Makefile builds phx_mtl_audit", "phx_mtl_audit.m" in makefile
          and "framework MetalPerformanceShaders" in makefile)
    check("Makefile exposes phx-mtl-audit and asset check",
          "phx-mtl-audit:" in makefile and "test-phx-mtl-audit-assets:" in makefile)
    check("tools/ai/README documents the probe", AI_README.exists()
          and "phx_mtl_audit" in AI_README.read_text())

    print("test_phx_mtl_audit_assets: %s" % ("FAIL (%d)" % failures if failures else "OK"))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())