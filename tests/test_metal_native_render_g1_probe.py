#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline validation for tools/metal_native_render_g1_probe.m (Item 166 G1 render probe).

All tests are strictly offline (zero Metal / GPU calls):
  * Source contract: MIT SPDX header, solid/textured/rounded-rect MSL shaders, BGRA8 buffer-backed
    offscreen targets, render opt-in telemetry env vars, fail-closed CLI flags, no live
    driver/system mutation paths.
  * Compilation with `xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror` into a temporary
    directory (zero warnings) and framework linkage check (Metal + Foundation only).
  * `--help` exits 0; `--dry-run` exits 0 and prints structured telemetry with `gpu_calls=0`
    for both control (default) and opt-in environments.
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
PROBE_SRC = ROOT / "tools/metal_native_render_g1_probe.m"


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("NVMTL_")}
    if extra:
        env.update(extra)
    return env


def nice_prefix():
    return ["nice", "-n", "15"] if shutil.which("nice") else []


class MetalNativeRenderG1ProbeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="metal-native-render-g1-probe-")
        cls.binary = Path(cls._tmp.name) / "metal_native_render_g1_probe"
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
        # Offscreen MSL scenes and bindings required by the Item 166 probe.
        self.assertIn('kVertexShader = "g1_quad_vs"', src)
        self.assertIn('kSolidShader = "g1_solid_fill_fs"', src)
        self.assertIn('kTexturedShader = "g1_textured_quad_fs"', src)
        self.assertIn('kRoundedShader = "g1_rounded_rect_clip_fs"', src)
        self.assertIn('kSceneSolid = "solid_quad"', src)
        self.assertIn('kSceneTextured = "textured_quad"', src)
        self.assertIn('kSceneRounded = "rounded_rect_clip"', src)
        self.assertIn("vertex G1VSOut g1_quad_vs", src)
        self.assertIn("[[vertex_id]]", src)
        self.assertIn("[[stage_in]]", src)
        self.assertIn("texture2d<float, access::sample> tex [[texture(0)]]", src)
        self.assertIn("sampler samp [[sampler(0)]]", src)
        self.assertIn("discard_fragment()", src)
        self.assertIn("MTLPixelFormatBGRA8Unorm", src)
        self.assertIn("MTLResourceStorageModeShared", src)
        self.assertIn("newBufferWithLength:len options:MTLResourceStorageModeShared", src)
        self.assertIn("newTextureWithDescriptor:td offset:0 bytesPerRow:bytes_per_row", src)
        self.assertIn("[device newLibraryWithSource:kProbeShaderSource", src)
        self.assertIn("newRenderPipelineStateWithDescriptor:", src)
        self.assertIn("renderCommandEncoderWithDescriptor:", src)
        self.assertIn("MTLLoadActionClear", src)
        self.assertIn("MTLLoadActionDontCare", src)
        self.assertIn("MTLStoreActionStore", src)
        self.assertIn("setVertexBuffer:", src)
        self.assertIn("setFragmentBuffer:", src)
        self.assertIn("setFragmentTexture:", src)
        self.assertIn("setFragmentSamplerState:", src)
        self.assertIn("drawPrimitives:MTLPrimitiveTypeTriangle", src)
        self.assertIn("getBytes:", src)
        # Telemetry env vars and structured status tokens.
        for key in (
            "NVMTL_RENDER_BACKEND",
            "NVMTL_RENDER_ALLOW_PROC",
            "NVMTL_NO_NATIVE_RENDER",
            "NVMTL_RENDER_ALLOW_G1B",
            "NVMTL_AIR_GRAPHICS_COMPILER",
        ):
            self.assertIn(key, src)
        self.assertIn("gpu_calls=0", src)
        self.assertIn("state=skipped", src)
        self.assertIn("state=refused", src)
        self.assertIn("reason=missing_i_understand_live_gpu", src)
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

        dry_control = subprocess.run(
            [str(self.binary), "--dry-run"],
            capture_output=True,
            text=True,
            timeout=15,
            env=clean_env(),
        )
        self.assertEqual(dry_control.returncode, 0, dry_control.stderr)
        self.assertEqual(dry_control.stderr, "")
        self.assertIn("MODE=dry-run", dry_control.stdout)
        self.assertIn("gpu_calls=0", dry_control.stdout)
        self.assertIn("state=skipped", dry_control.stdout)
        self.assertIn("scene=solid_quad", dry_control.stdout)
        self.assertIn("scene=textured_quad", dry_control.stdout)
        self.assertIn("scene=rounded_rect_clip", dry_control.stdout)
        self.assertIn("format=BGRA8Unorm", dry_control.stdout)
        self.assertIn("target=64x64", dry_control.stdout)
        self.assertIn("pixels=4096", dry_control.stdout)
        self.assertIn("NVMTL_RENDER_BACKEND=(unset)", dry_control.stdout)
        self.assertIn("NVMTL_RENDER_ALLOW_PROC=(unset)", dry_control.stdout)
        self.assertIn("NVMTL_NO_NATIVE_RENDER=(unset)", dry_control.stdout)
        self.assertIn("NVMTL_RENDER_ALLOW_G1B=(unset)", dry_control.stdout)
        self.assertIn("NVMTL_AIR_GRAPHICS_COMPILER=(unset)", dry_control.stdout)
        self.assertIn("render_mode=control", dry_control.stdout)
        self.assertNotIn("MODE=live", dry_control.stdout)
        self.assertNotIn("gpu_calls=1", dry_control.stdout)

        env_optin = clean_env(
            {
                "NVMTL_RENDER_BACKEND": "native",
                "NVMTL_RENDER_ALLOW_PROC": "metal_native_render_g1_probe",
                "NVMTL_NO_NATIVE_RENDER": "0",
                "NVMTL_RENDER_ALLOW_G1B": "1",
                "NVMTL_AIR_GRAPHICS_COMPILER": "nir",
            }
        )
        dry_optin = subprocess.run(
            [str(self.binary), "--dry-run"],
            capture_output=True,
            text=True,
            timeout=15,
            env=env_optin,
        )
        self.assertEqual(dry_optin.returncode, 0, dry_optin.stderr)
        self.assertEqual(dry_optin.stderr, "")
        self.assertIn("NVMTL_RENDER_BACKEND=native", dry_optin.stdout)
        self.assertIn("NVMTL_RENDER_ALLOW_PROC=metal_native_render_g1_probe", dry_optin.stdout)
        self.assertIn("NVMTL_NO_NATIVE_RENDER=0", dry_optin.stdout)
        self.assertIn("NVMTL_RENDER_ALLOW_G1B=1", dry_optin.stdout)
        self.assertIn("NVMTL_AIR_GRAPHICS_COMPILER=nir", dry_optin.stdout)
        self.assertIn("render_mode=optin", dry_optin.stdout)
        self.assertNotIn("MODE=live", dry_optin.stdout)
        self.assertNotIn("gpu_calls=1", dry_optin.stdout)

        env_kill = dict(env_optin)
        env_kill["NVMTL_NO_NATIVE_RENDER"] = "1"
        dry_kill = subprocess.run(
            [str(self.binary), "--dry-run"],
            capture_output=True,
            text=True,
            timeout=15,
            env=env_kill,
        )
        self.assertEqual(dry_kill.returncode, 0, dry_kill.stderr)
        self.assertEqual(dry_kill.stderr, "")
        self.assertIn("NVMTL_NO_NATIVE_RENDER=1", dry_kill.stdout)
        self.assertIn("render_mode=control", dry_kill.stdout)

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
