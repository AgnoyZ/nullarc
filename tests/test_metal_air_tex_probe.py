#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline validation for tools/metal_air_tex_probe.m (Wave 6 2D texture AIR probe).

All tests are strictly offline (zero Metal / GPU calls):
  * Source contract: MIT SPDX header, both 2D texture MSL kernels, RGBA32Float texture,
    telemetry env vars, fail-closed CLI flags, no live driver/system mutation paths.
  * Compilation with `xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror` into a temporary
    directory (zero warnings) and framework linkage check (Metal + Foundation only).
  * `--help` exits 0; `--dry-run` exits 0 and prints structured telemetry with `gpu_calls=0`.
  * `--live` without `--i-understand-live-gpu` exits 3 with `gpu_calls=0` and `state=refused`.
  * Usage errors exit 2 without touching Metal.
"""

from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PROBE_SRC = ROOT / "tools/metal_air_tex_probe.m"


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("NVMTL_")}
    if extra:
        env.update(extra)
    return env


def nice_prefix():
    return ["nice", "-n", "15"] if shutil.which("nice") else []


class MetalAirTexProbeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="metal-air-tex-probe-")
        cls.binary = Path(cls._tmp.name) / "metal_air_tex_probe"
        cls.source = PROBE_SRC.read_text(encoding="utf-8")
        built = subprocess.run(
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
        cls.build = built

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def test_source_contract_and_license(self):
        src = self.source
        self.assertIn("SPDX-License-Identifier: MIT", src)
        self.assertIn("#import <Metal/Metal.h>", src)
        self.assertIn("#import <Foundation/Foundation.h>", src)
        # 2D texture MSL kernels and bindings required by the Wave 6 probe.
        self.assertIn('kCopyKernel = "tex_copy_f32"', src)
        self.assertIn('kSampleKernel = "tex_sample_f32"', src)
        self.assertIn("texture2d<float, access::read> src [[texture(0)]]", src)
        self.assertIn("texture2d<float, access::sample> src [[texture(0)]]", src)
        self.assertIn("sampler s [[sampler(0)]]", src)
        self.assertIn("device float4 *dst [[buffer(0)]]", src)
        self.assertIn("constant uint2 &dims [[buffer(1)]]", src)
        self.assertIn("[[thread_position_in_grid]]", src)
        self.assertIn("MTLPixelFormatRGBA32Float", src)
        self.assertIn("[device newLibraryWithSource:kProbeKernelSource", src)
        self.assertIn("dispatchThreads:", src)
        # Telemetry env vars and structured status tokens.
        for key in (
            "NVMTL_COMPUTE_BACKEND",
            "NVMTL_AIR_COMPILER",
            "NVMTL_AIR_COMPILER_TEX",
            "NVMTL_COMPUTE_WAVE_SIZE",
        ):
            self.assertIn(key, src)
        self.assertIn("gpu_calls=0", src)
        self.assertIn("state=refused", src)
        self.assertIn("--i-understand-live-gpu", src)
        # Live device creation is only inside live_main(), reached after the explicit ack gate.
        device_expr = "id<MTLDevice> device = MTLCreateSystemDefaultDevice();"
        self.assertEqual(src.count(device_expr), 1)
        live_def = src.index("static int live_main(void)")
        device_call = src.index(device_expr)
        main_def = src.index("int main(int argc, char **argv)")
        ack_gate = src.index("if (!ack_live)")
        main_live_call = src.index("return live_main();")
        self.assertLess(live_def, device_call)
        self.assertLess(device_call, main_def)
        self.assertLess(main_def, ack_gate)
        self.assertLess(ack_gate, main_live_call)
        # No live driver/system mutation paths or commands in the probe.
        forbidden = [
            "/Library/GPUBundles",
            "/System/Library",
            "/private/var/",
            "kmutil",
            "renamex_np",
            "nvrm610.conf",
            "codesign",
        ]
        for token in forbidden:
            self.assertNotIn(token, src)

    def test_compiles_cleanly_with_zero_warnings(self):
        self.assertEqual(self.build.returncode, 0, self.build.stderr)
        self.assertEqual(self.build.stderr.strip(), "")
        self.assertTrue(self.binary.is_file())
        linkage = subprocess.check_output(
            ["otool", "-L", str(self.binary)], text=True, timeout=30
        )
        self.assertIn("/Metal.framework/", linkage)
        self.assertIn("/Foundation.framework/", linkage)
        self.assertNotIn("NVMTLDriver", linkage)
        self.assertNotIn("libnullarc_air_nir", linkage)

    def test_help_and_dry_run_are_offline(self):
        help_run = subprocess.run(
            [str(self.binary), "--help"], capture_output=True, text=True, timeout=15, env=clean_env()
        )
        self.assertEqual(help_run.returncode, 0, help_run.stderr)
        self.assertIn("--dry-run", help_run.stdout)
        self.assertIn("--live", help_run.stdout)
        self.assertIn("--i-understand-live-gpu", help_run.stdout)
        self.assertIn("--help", help_run.stdout)

        env = clean_env(
            {
                "NVMTL_COMPUTE_BACKEND": "native",
                "NVMTL_AIR_COMPILER": "nir",
                "NVMTL_AIR_COMPILER_TEX": "1",
                "NVMTL_COMPUTE_WAVE_SIZE": "32",
            }
        )
        dry = subprocess.run(
            [str(self.binary), "--dry-run"], capture_output=True, text=True, timeout=15, env=env
        )
        self.assertEqual(dry.returncode, 0, dry.stderr)
        self.assertEqual(dry.stderr, "")
        self.assertIn("MODE=dry-run", dry.stdout)
        self.assertIn("gpu_calls=0", dry.stdout)
        self.assertIn("state=skipped", dry.stdout)
        self.assertIn("kernel=tex_copy_f32", dry.stdout)
        self.assertIn("kernel=tex_sample_f32", dry.stdout)
        self.assertIn("texture=64x64", dry.stdout)
        self.assertIn("format=RGBA32Float", dry.stdout)
        self.assertIn("pixels=4096", dry.stdout)
        self.assertIn("NVMTL_COMPUTE_BACKEND=native", dry.stdout)
        self.assertIn("NVMTL_AIR_COMPILER=nir", dry.stdout)
        self.assertIn("NVMTL_AIR_COMPILER_TEX=1", dry.stdout)
        self.assertIn("NVMTL_COMPUTE_WAVE_SIZE=32", dry.stdout)
        self.assertNotIn("MODE=live", dry.stdout)
        self.assertNotIn("gpu_calls=1", dry.stdout)

    def test_live_requires_explicit_ack_and_usage_errors(self):
        refused = subprocess.run(
            [str(self.binary), "--live"], capture_output=True, text=True, timeout=15, env=clean_env()
        )
        self.assertEqual(refused.returncode, 3, refused.stderr)
        self.assertEqual(refused.stderr, "")
        self.assertIn("MODE=live", refused.stdout)
        self.assertIn("gpu_calls=0", refused.stdout)
        self.assertIn("state=refused", refused.stdout)
        self.assertIn("reason=missing_i_understand_live_gpu", refused.stdout)
        self.assertNotIn("MODE=dry-run", refused.stdout)

        bad_mix = subprocess.run(
            [str(self.binary), "--live", "--dry-run"],
            capture_output=True,
            text=True,
            timeout=15,
            env=clean_env(),
        )
        self.assertEqual(bad_mix.returncode, 2)
        bad_ack = subprocess.run(
            [str(self.binary), "--dry-run", "--i-understand-live-gpu"],
            capture_output=True,
            text=True,
            timeout=15,
            env=clean_env(),
        )
        self.assertEqual(bad_ack.returncode, 2)
        no_args = subprocess.run(
            [str(self.binary)], capture_output=True, text=True, timeout=15, env=clean_env()
        )
        self.assertEqual(no_args.returncode, 2)
        bad_arg = subprocess.run(
            [str(self.binary), "--bogus"], capture_output=True, text=True, timeout=15, env=clean_env()
        )
        self.assertEqual(bad_arg.returncode, 2)
        self.assertRegex(bad_arg.stderr, re.compile(r"unknown argument"))


if __name__ == "__main__":
    unittest.main()
