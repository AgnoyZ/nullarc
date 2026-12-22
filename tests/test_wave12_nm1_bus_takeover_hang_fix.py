#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 12 W12-NM1 (Item 239) offline contract tests.

Verifies the static/wiring contracts of the three W12-NM1 deliverables:
  1. VMIDB_SHARED bus TAKEOVER hang fix: the unified bus emits only the verified
     CP-DMA packet envelope (no unverified compute-blit DISPATCH_DIRECT plan),
     the blit engine defaults to fail-closed unsupported for compute-only ops,
     and the bus compute-dispatch entry fails closed.
  2. Headless native present is routed through nvmtl_present_native_execute_ex
     with a real window-attached classification (windowed CAMetalLayer still
     takes native present; headless fails closed to RADV with headless_rejects).
  3. Surf-share export success evidence carries cookie/live/cap and native
     present success carries descriptor va/pitch/len/cookie under opt-in logs.
"""

from __future__ import annotations

from pathlib import Path
import re
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


BLIT_C = "src/nmplugin/nvmtl_native_blit.c"
BLIT_H = "src/nmplugin/nvmtl_native_blit.h"
BUS_C = "src/nmplugin/nvmtl_native_metal_bus.c"
OBJC_M = "src/nmplugin/NVMTLObjects.m"
OBJC_H = "src/nmplugin/NVMTLObjects.h"
WINDOW_ATTACH_H = "src/nmplugin/nvmtl_present_window_attach.h"
SURF_C = "src/nmplugin/nvmtl_surf_share.c"
MAKEFILE = "Makefile"
CI = "tools/nullarc_offline_ci.py"
DOC = "docs/wave12-nm1-bus-takeover-hang-root-cause.md"
PROBE = "tools/metal_native_bus_takeover_probe.m"


class Wave12Nm1Tests(unittest.TestCase):
    def test_blit_engine_defaults_to_hardware_safe_cp_dma(self) -> None:
        c = read(BLIT_C)
        h = read(BLIT_H)
        # New fail-closed status + default-off planner opt-in.
        self.assertIn("NVMTL_NBLIT_ERR_UNSUPPORTED_OP", h)
        self.assertIn("allow_unverified_compute_plan", h)
        self.assertIn("force_raw_wait_first_dma", h)
        self.assertIn("nvmtl_nblit_verify_ib_safe", h)
        self.assertIn('return "unsupported operation (needs compute shader)";', c)
        self.assertIn("ctx->allow_unverified_compute_plan = 0;", c)
        self.assertIn("nblit_compute_plan_enabled", c)
        # Unaligned fill / padded texture rows / tiled/compressed / mipmaps fail closed.
        self.assertIn("Unaligned spans need a compute shader; the default hardware-safe mode fails closed.",
                      c)
        self.assertIn("Hardware-safe row-wise CP-DMA for padded / sub-rect linear textures.", c)
        self.assertIn("Hardware-safe row-wise CP-DMA read for padded / sub-rect linear textures.", c)
        self.assertIn("Hardware-safe row-wise CP-DMA: identical format, linear, uncompressed.", c)
        self.assertIn("Downsampling needs a compute shader; default hardware-safe mode fails closed.", c)
        self.assertIn("NVMTL_NBLIT_ERR_UNSUPPORTED_OP", c)

    def test_bus_blits_emit_only_verified_packets(self) -> None:
        bus = read(BUS_C)
        self.assertIn("ctx.allow_unverified_compute_plan = 0;", bus)
        self.assertIn("ctx.force_raw_wait_first_dma = prior_packets;", bus)
        self.assertIn("nvmtl_nblit_verify_ib_safe(ib, dwords, &vinfo, &bad_at)", bus)
        self.assertIn("NVMTL_NBLIT_ERR_UNSUPPORTED_OP", bus)
        # Compute dispatch is fail-closed: no unverified PGM_LO/HI-only DISPATCH_DIRECT
        # packet emitter may remain in the bus.
        self.assertNotIn("SET_SH_REG(3 payloads)", bus)
        self.assertNotIn("NVMTL_NBLIT_DISPATCH_DIRECT_HEADER;", bus)
        idx = bus.index("nvmtl_native_bus_compute_dispatch(")
        tail = bus[idx:idx + 4000]
        self.assertIn("fail closed", tail)
        self.assertIn("bus_decide_unsupported(bus, op, NVMTL_NATIVE_REASON_UNSUPPORTED_OP, 0, out_decision)",
                      tail)

    def test_headless_native_present_uses_window_attached_gate(self) -> None:
        m = read(OBJC_M)
        h = read(OBJC_H)
        self.assertIn("_presentWindowAttached", h)
        self.assertIn("_presentWindowAttached", m)
        self.assertIn("nvmtl_present_drawable_window_attached", m)
        self.assertIn("nvmtl_present_native_execute_ex(&pt, &d, _presentFenceVa, _presentFenceSeq, 0, window_attached,",
                      m)
        self.assertNotIn("nvmtl_present_native_execute(&pt", m)
        self.assertIn("const int window_attached = _presentWindowAttached ? 1 : 0;", m)
        self.assertIn("headless_rejects=%llu", m)
        # The helper (shared header since W13-NM2) must check layer/delegate window
        # attachment and the on-screen window fallback, never unconditionally return attached.
        helper = read(WINDOW_ATTACH_H)
        self.assertIn('sel_registerName("superlayer")', helper)
        self.assertIn('"window"', helper)
        self.assertIn("CGWindowListCopyWindowInfo", helper)
        self.assertIn("kCGWindowOwnerPID", helper)

    def test_success_path_observability_fields(self) -> None:
        surf = read(SURF_C)
        self.assertIn("cookie=%llu live=%u cap=%u", surf)
        self.assertIn("cookie=%llu, ", surf)
        self.assertIn("nvmtl_surf_share_live_count()", surf)
        self.assertIn("(unsigned)NVMTL_SS_MAX_SURFACES", surf)
        m = read(OBJC_M)
        self.assertIn("va=0x%llx pitch=%u len=%llu", m)
        self.assertIn("cookie=%llu width=%u height=%u window_attached=%d", m)
        self.assertIn('nvmtl_present_env_exact_one("NVMTL_RENDER_G2_LOG")', m)
        self.assertIn('nvmtl_present_env_exact_one("NVMTL_PHX_SS_EVIDENCE")', m)
        self.assertIn("said_success_desc", m)

    def test_root_cause_doc_and_no_kernel_change(self) -> None:
        doc = read(DOC)
        for tok in (
            "debug.phx_hang_kills",
            "DISPATCH_DIRECT",
            "COMPUTE_PGM_LO",
            "write_compute_dispatch_raw",
            "PKT3_DMA_DATA",
            "WindowServer",
            "headless_radv_fallback",
        ):
            self.assertIn(tok, doc)
        tables = read("src/phxbringup/v2/PhxV2Tables.h")
        m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "36")

    def test_probe_contracts_and_new_tests_wired(self) -> None:
        probe = read(PROBE)
        for tok in ("native_bus_takeover", "radv_fallback", "native_takeover", "probe_native_vmidb_hint"):
            self.assertIn(tok, probe)
        present_probe = read("tools/metal_native_present_probe.m")
        for tok in ("headless_radv_fallback", "windowed_native", "windowed_radv_fallback"):
            self.assertIn(tok, present_probe)
        self.assertTrue((ROOT / "tests/test_wave12_nm1_blit_safety.c").is_file())
        mk = read(MAKEFILE)
        self.assertIn("test-wave12-nm1", mk)
        self.assertIn("test_wave12_nm1_blit_safety", mk)
        self.assertIn("test_wave12_nm1_bus_takeover_hang_fix.py", mk)
        ci = read(CI)
        self.assertIn("wave12-nm1", ci)
        self.assertIn("test-wave12-nm1", ci)
        # The new safety/contract C suites are also wired into the phx bridge test.
        bridge = read("tests/test_native_bus_phx_bridge.c")
        self.assertIn("test_vmidb_shared_probe_blit_contract", bridge)
        self.assertIn("walk_contract_ib", bridge)
        self.assertIn("c.setsh == 0u && c.disp == 0u", bridge)


if __name__ == "__main__":
    sys.exit(0 if unittest.main(exit=False).result.wasSuccessful() else 1)
