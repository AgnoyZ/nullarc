#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline validation for tools/metal_native_render_g1_compositor_probe.m (Item 173 / P5-2).

All tests are strictly offline (ZERO Metal / GPU calls):
  * Source contract: MIT SPDX header, 4 WindowServer-style 2D compositor scenes
    (3-layer premultiplied alpha stack, scissor dirty-region update, sRGB vs UNORM parity,
    fail-closed unsupported blend mode), strict --live acknowledgement gate, no live
    system/driver mutation paths.
  * Compilation with `xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror` into a temporary
    directory (0 warnings) and linkage check (Metal + Foundation only).
  * `--help`, `--dry-run`, `--validate-source`, and `--self-test` all exit 0 with `gpu_calls=0`.
  * `--live` without `--i-understand-live-gpu` exits 3 with `gpu_calls=0` and `state=refused`.
  * Usage errors exit 2 without touching Metal.
"""

from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PROBE_SRC = ROOT / "tools/metal_native_render_g1_compositor_probe.m"


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("NVMTL_")}
    if extra:
        env.update(extra)
    return env


def nice_prefix():
    return ["nice", "-n", "15"] if shutil.which("nice") else []


class MetalNativeRenderG1CompositorProbeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="metal-g1-compositor-probe-")
        cls.binary = Path(cls._tmp.name) / "metal_native_render_g1_compositor_probe"
        cls.source = PROBE_SRC.read_text(encoding="utf-8")
        cls.build = subprocess.run(
            nice_prefix()
            + [
                "xcrun",
                "clang",
                "-fobjc-arc",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-framework",
                "Metal",
                "-framework",
                "Foundation",
                str(PROBE_SRC),
                "-o",
                str(cls.binary),
            ],
            capture_output=True,
            text=True,
            timeout=120,
        )

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def test_source_contract_and_license(self):
        src = self.source
        self.assertIn("SPDX-License-Identifier: MIT", src)
        for token in (
            "window_stack_3layer_premul",
            "scissor_dirty_regions",
            "srgb_vs_unorm_blend_parity",
            "fail_closed_unsupported_blend",
            "MTLPixelFormatBGRA8Unorm",
            "MTLPixelFormatBGRA8Unorm_sRGB",
            "MTLBlendOperationMin",
            "MTLBlendFactorOneMinusSourceAlpha",
            "NVMTL_RENDER_SHADOW_DIFF",
            "NVMTL_RENDER_SHADOW_DIFF_TOL",
            "--self-test",
            "--dry-run",
            "--validate-source",
            "--i-understand-live-gpu",
        ):
            self.assertIn(token, src)

        # Device creation must appear exactly once inside live_main() behind the ack gate.
        device_expr = "id<MTLDevice> device = MTLCreateSystemDefaultDevice();"
        self.assertEqual(src.count(device_expr), 1)
        self.assertLess(src.index("static int live_main(void)"), src.index(device_expr))
        self.assertLess(src.index(device_expr), src.index("int main(int argc, char **argv)"))
        self.assertLess(src.index("if (!ack_live)"), src.index("return live_main();"))

        for forbidden in (
            "/Library/GPUBundles",
            "/System/Library",
            "/private/var/",
            "kmutil",
            "renamex_np",
            "nvrm610.conf",
            "codesign",
        ):
            self.assertNotIn(forbidden, src)

    def test_compiles_cleanly_zero_warnings(self):
        self.assertEqual(self.build.returncode, 0, self.build.stderr)
        self.assertEqual(self.build.stderr.strip(), "")
        self.assertTrue(self.binary.is_file())
        linkage = subprocess.check_output(["otool", "-L", str(self.binary)], text=True, timeout=30)
        self.assertIn("/Metal.framework/", linkage)
        self.assertIn("/Foundation.framework/", linkage)
        self.assertNotIn("NVMTLDriver", linkage)

    def test_offline_modes_zero_gpu_calls(self):
        h = subprocess.run([str(self.binary), "--help"], capture_output=True, text=True, timeout=15, env=clean_env())
        self.assertEqual(h.returncode, 0, h.stderr)
        self.assertIn("--self-test", h.stdout)
        self.assertIn("--dry-run", h.stdout)
        self.assertIn("--validate-source", h.stdout)

        dry = subprocess.run(
            [str(self.binary), "--dry-run"], capture_output=True, text=True, timeout=15, env=clean_env()
        )
        self.assertEqual(dry.returncode, 0, dry.stderr)
        self.assertIn("MODE=dry-run gpu_calls=0 state=skipped", dry.stdout)
        self.assertIn("shadow_diff=off", dry.stdout)
        self.assertIn("scene=window_stack_3layer_premul", dry.stdout)
        self.assertIn("scene=scissor_dirty_regions", dry.stdout)
        self.assertIn("scene=srgb_vs_unorm_blend_parity", dry.stdout)
        self.assertIn("scene=fail_closed_unsupported_blend", dry.stdout)

        val = subprocess.run(
            [str(self.binary), "--validate-source"], capture_output=True, text=True, timeout=15, env=clean_env()
        )
        self.assertEqual(val.returncode, 0, val.stderr)
        self.assertIn("MODE=validate-source gpu_calls=0 state=ok", val.stdout)

        st = subprocess.run(
            [str(self.binary), "--self-test"],
            capture_output=True,
            text=True,
            timeout=15,
            env=clean_env({"NVMTL_RENDER_SHADOW_DIFF": "1", "NVMTL_RENDER_SHADOW_DIFF_TOL": "1"}),
        )
        self.assertEqual(st.returncode, 0, st.stderr)
        self.assertIn("shadow_diff=on", st.stdout)
        self.assertIn("summary: mode=self-test scenes=4 passed=4 failed=0 gpu_calls=0", st.stdout)

    def test_live_refusal_and_usage_errors(self):
        ref = subprocess.run(
            [str(self.binary), "--live"], capture_output=True, text=True, timeout=15, env=clean_env()
        )
        self.assertEqual(ref.returncode, 3, ref.stderr)
        self.assertIn("MODE=live gpu_calls=0 state=refused", ref.stdout)
        self.assertIn("reason=missing_i_understand_live_gpu", ref.stdout)

        bad = subprocess.run(
            [str(self.binary), "--dry-run", "--self-test"], capture_output=True, text=True, timeout=15, env=clean_env()
        )
        self.assertEqual(bad.returncode, 2)

        bad_ack = subprocess.run(
            [str(self.binary), "--dry-run", "--i-understand-live-gpu"],
            capture_output=True,
            text=True,
            timeout=15,
            env=clean_env(),
        )
        self.assertEqual(bad_ack.returncode, 2)


if __name__ == "__main__":
    unittest.main()
