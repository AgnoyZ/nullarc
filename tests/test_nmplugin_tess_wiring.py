#!/usr/bin/env python3
"""CPU-only wiring checks for the Item 169 tessellation hang fix.

The behavioral tests live in tests/test_nmplugin_tess_synth.c, which compiles
src/nmplugin/nvmtl_tess_synth.h and src/nmplugin/nvmtl_tess_draw.h directly.
This test checks that the production driver actually uses those helpers and
that the old buggy patterns are gone:
  * the synthesized TCS is built from the shared header (no stale copy);
  * per-patch factor offsets index by the patch id, not draw order;
  * tessellation levels are sanitized before the Pow2 Log2/Exp2 path;
  * a direct draw with instanceCount 0 no longer becomes one instance;
  * NVMTLObjects.m validates factor/patch/control-point/indirect ranges;
  * maxTessellationFactor clamps safely even for NaN;
  * no process-name blocklist or CPU fallback is introduced.
"""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]
NM = ROOT / "src/nmplugin"


def read(name: str) -> str:
    return (NM / name).read_text(encoding="utf-8")


def patch_draw_body(src: str) -> str:
    """The body of nvmtl_vk_cmd_draw_patches, so checks cannot match other draws."""
    at = src.index("int nvmtl_vk_cmd_draw_patches(")
    return src[at:src.index("\n}\n", at)]


class TessSynthWiring(unittest.TestCase):
    def test_nvmtl_vk_uses_shared_synth_header(self):
        vk = read("nvmtl_vk.c")
        self.assertIn('#include "nvmtl_tess_synth.h"', vk)
        self.assertIn('#include "nvmtl_tess_draw.h"', vk)
        self.assertNotIn("static uint32_t *nvmtl_tess_make_tcs", vk,
                         "the synthesizer must live in nvmtl_tess_synth.h only")

    def test_tcs_factor_sanitization_and_pid_addressing(self):
        h = read("nvmtl_tess_synth.h")
        # Ordered positivity test runs on every factor and feeds a select before Log2/Exp2.
        self.assertIn("uint32_t pos = nvt_op2(&c, 186, c.t_bool, x, z)", h)
        self.assertIn("uint32_t safe = nvt_sel(&c, F, pos, x, one)", h)
        self.assertIn("nvt_ext1(&c, F, 30, safe)", h)
        # Inner factors are sanitized and every tess level is gated by the outer-valid mask.
        self.assertIn("e[k] = nvt_sel(&c, F, pos, safe, k < ne ? z : one);", h)
        self.assertIn("uint32_t x = nvt_sel(&c, F, ok, e[k], z);", h)
        # Per-patch factor offset uses pid (patchIndexBuffer when bound), not pos.
        self.assertIn(
            "if (td->stepfn & 1) fa = nvt_add64(&c, fa, nvt_op2(&c, 132, U64, nvt_widen(&c, pid), nvt_k64(&c, fsz)));",
            h)
        self.assertNotIn("nvt_widen(&c, pos), nvt_k64(&c, fsz)", h)
        # maxf is clamped with NaN-safe ordered comparisons.
        self.assertIn("if (!(maxf >= 1.0f)) maxf = 1.0f;", h)
        self.assertIn("if (maxf > 64.0f) maxf = 64.0f;", h)

    def test_draw_patches_zero_instance_and_bounds_wiring(self):
        vk = read("nvmtl_vk.c")
        self.assertIn("nvmtl_tess_direct_draw_ok(count, instances)", vk)
        # Scope to the patch-draw function: the plain draw paths keep their own
        # (unrelated) instance-count floor.
        body = patch_draw_body(vk)
        self.assertNotIn("instances ? instances : 1", body)
        self.assertIn("pvkCmdDraw(c->cb, count, instances, start, baseInstance)", body)
        self.assertIn("out->tess_fsz = td->patch_type == 2 ? 12 : 8; out->tess_stepfn = td->stepfn;", vk)
        hdr = read("nvmtl_vk.h")
        self.assertIn("tess_fsz, tess_stepfn", hdr)

        obj = read("NVMTLObjects.m")
        self.assertIn('#include "nvmtl_tess_draw.h"', obj)
        self.assertIn("nvmtl_tess_draw_bounds_check(&tb)", obj)
        self.assertIn("nvmtl_tess_direct_draw_ok((uint32_t)count, (uint32_t)instances)", obj)

    def test_max_tessellation_factor_nan_safe_clamp(self):
        dev = read("NVMTLDevice.m")
        self.assertIn("if (!(mf <= 64.0f)) mf = 64.0f; if (!(mf >= 1.0f)) mf = 1.0f;", dev)

    def test_no_process_blocklist_or_cpu_fallback(self):
        # Assembled from fragments so this file does not itself carry the name of
        # the app whose crash motivated the fix.
        app = "AvatarPicker" + "Memoji" + "Picker"
        for p in [NM / "nvmtl_tess_synth.h", NM / "nvmtl_tess_draw.h",
                  NM / "nvmtl_vk.c", NM / "NVMTLObjects.m", NM / "NVMTLDevice.m"]:
            text = p.read_text(encoding="utf-8")
            self.assertNotIn(app, text)
            self.assertNotIn(app[len("AvatarPicker"):], text)
        h = read("nvmtl_tess_synth.h")
        self.assertNotIn("blocklist", h.lower())


if __name__ == "__main__":
    unittest.main(verbosity=2)
