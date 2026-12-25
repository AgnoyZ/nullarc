#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline validation for tools/metal_native_render_g2_probe.m (Item 171 G2 3D render probe).

Wave 7C / P10-3b (Item 206) extends the probe with textured_quad, msaa4x_resolve and
multipass_two_pass scenes in addition to the five G2 baseline scenes.

All tests are strictly offline (zero Metal / GPU calls; `--live --i-understand-live-gpu` is
never invoked):
  * Source contract: MIT SPDX header, synthetic MSL 3D shaders (VBO BDA + solid/MRT fragments),
    five scenes covering non-indexed VBO, indexed VBO+IBO (UInt16 and UInt32), D32F depth,
    separate stencil + 2-MRT targets, and combined Depth32Float_Stencil8 fail-closed fallback.
  * Clean compilation with `xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror` (zero warnings)
    and framework linkage check (Metal + Foundation only).
  * Offline modes (`--help`, `--dry-run`, `--self-test`, `--validate-source`) exit 0 with
    `gpu_calls=0` under control, opt-in, and kill-switch environments.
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
PROBE_SRC = ROOT / "tools/metal_native_render_g2_probe.m"


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("NVMTL_")}
    if extra:
        env.update(extra)
    return env


def nice_prefix():
    return ["nice", "-n", "15"] if shutil.which("nice") else []


class MetalNativeRenderG2ProbeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="metal-native-render-g2-probe-")
        cls.binary = Path(cls._tmp.name) / "metal_native_render_g2_probe"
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
                "-framework",
                "IOSurface",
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
        self.assertIn("#import <Metal/Metal.h>", src)
        self.assertIn("#import <Foundation/Foundation.h>", src)
        self.assertIn("#import <IOSurface/IOSurface.h>", src)

        # Synthetic MSL 3D shaders and scene identifiers.
        self.assertIn('kVertexShader  = "g2_vbo_vs"', src)
        self.assertIn('kSolidShader   = "g2_solid_fs"', src)
        self.assertIn('kMrtShader     = "g2_mrt_fs"', src)
        self.assertIn('kSceneVboTriangle   = "vbo_triangle"', src)
        self.assertIn('kSceneIndexedQuad   = "indexed_quad"', src)
        self.assertIn('kSceneDepthD32F     = "depth_d32f_overlap"', src)
        self.assertIn('kSceneStencilMrt    = "stencil_mrt"', src)
        self.assertIn('kSceneFailClosed    = "failclosed_d16_depth"', src)
        self.assertIn('kTexturedShader     = "g2_textured_fs"', src)
        self.assertIn('kSceneTexturedQuad  = "textured_quad"', src)
        self.assertIn('kSceneMsaaResolve   = "msaa4x_resolve"', src)
        self.assertIn('kSceneMultipass     = "multipass_two_pass"', src)
        self.assertIn('kSceneIosurfaceVbo  = "iosurface_vbo_triangle"', src)
        self.assertIn('kSceneIosurfaceLoad = "iosurface_textured_load"', src)
        self.assertIn('kSceneMultiPipeline   = "multi_pipeline_state"', src)
        self.assertIn('kSceneVertexDescriptor = "vertex_descriptor_stage_in"', src)
        self.assertIn('kSceneDepthD16      = "depth_d16_overlap"', src)
        self.assertIn('kSceneIndexedU16U32 = "indexed_u16_u32_draw"', src)
        self.assertIn('kSceneInstanced     = "instanced_draw"', src)
        self.assertIn('kSceneMultipassRtt  = "multipass_rtt_same_cb"', src)
        self.assertIn('kSceneSrgbRgba16f   = "srgb_and_rgba16f_formats"', src)
        self.assertIn('kSceneR8Rg8         = "r8_rg8_mask_sample"', src)
        self.assertIn('kSceneFailClosedD24S8 = "failclosed_depth24s8"', src)
        self.assertIn('kSceneFailClosedMsaa2x = "failclosed_msaa2x"', src)
        # Wave 15 W15-NM1 scenes.
        self.assertIn('kSceneMultipassThreePass = "multipass_three_pass_chain"', src)
        self.assertIn('kSceneFailClosedMultipassMsaa = "failclosed_multipass_msaa4x_pass2"', src)
        self.assertIn("run_scene_multipass_three_pass_chain", src)
        self.assertIn("run_scene_failclosed_multipass_msaa4x", src)
        self.assertIn('kStageInShader      = "g2_stage_in_vs"', src)
        self.assertIn('kPremulShader       = "g2_premul_fs"', src)
        self.assertIn('kInstancedShader    = "g2_instanced_vs"', src)
        self.assertIn("g2_instanced_vs(uint vid [[vertex_id]]", src)
        self.assertIn("uint iid [[instance_id]]", src)
        self.assertIn("instanceCount:3 baseInstance:0", src)
        self.assertIn("MTLPixelFormatR8Unorm", src)
        self.assertIn("MTLPixelFormatRG8Unorm", src)
        self.assertIn("MTLPixelFormatRGBA16Float", src)
        self.assertIn("MTLPixelFormatBGRA8Unorm_sRGB", src)
        self.assertIn("MTLPixelFormatDepth24Unorm_Stencil8", src)
        self.assertIn("baseVertex:1 baseInstance:0", src)
        self.assertIn("same_command_buffer=1", src)
        self.assertIn("sample_count=4 msaa=4x", src)
        self.assertIn("unsupported_msaa=1 fail_closed_to_radv=1", src)
        self.assertIn("--scene", src)
        self.assertIn("--skip-scene", src)
        self.assertIn("probe_scene_filter", src)
        self.assertIn("g2_stage_in_vs(G2StageInVertex in [[stage_in]])", src)
        self.assertIn("float3 pos [[attribute(0)]]", src)
        self.assertIn("uchar4 color [[attribute(1)]]", src)
        self.assertIn("fragment float4 g2_premul_fs", src)
        self.assertIn("IOSurfaceCreate", src)
        self.assertIn("make_probe_iosurface", src)
        self.assertIn("newTextureWithDescriptor:td iosurface:surf plane:0", src)
        self.assertIn("IOSurfaceLock", src)
        self.assertIn("run_scene_iosurface_vbo", src)
        self.assertIn("run_scene_iosurface_load", src)
        self.assertIn("make_premul_pipeline", src)
        self.assertIn("make_stage_in_pipeline", src)
        self.assertIn("run_scene_multi_pipeline_state", src)
        self.assertIn("run_scene_vertex_descriptor_stage_in", src)
        self.assertIn("MTLVertexFormatFloat3", src)
        self.assertIn("MTLVertexFormatUChar4", src)
        self.assertIn("MTLVertexStepFunctionPerVertex", src)
        self.assertIn("MTLBlendFactorOneMinusSourceAlpha", src)
        self.assertIn("summary: scenes=%d checks=%d", src)
        self.assertIn("NVMTL_RENDER_G2_LOG", src)
        self.assertIn("fragment float4 g2_textured_fs", src)
        self.assertIn("texture2d<float> tex [[texture(0)]]", src)
        self.assertIn("sampler samp [[sampler(0)]]", src)
        self.assertIn("tex.sample(samp, in.uv)", src)
        self.assertIn("MTLTextureType2DMultisample", src)
        self.assertIn("MTLStoreActionMultisampleResolve", src)
        self.assertIn("rasterSampleCount = samples", src)
        self.assertIn("setFragmentTexture:src_tex atIndex:0", src)
        self.assertIn("setFragmentSamplerState:sampler atIndex:0", src)
        self.assertIn("renderCommandEncoderWithDescriptor:rpd1", src)
        self.assertIn("renderCommandEncoderWithDescriptor:rpd2", src)
        self.assertIn("vertex G2VSOut g2_vbo_vs", src)
        self.assertIn("device const G2Vertex *verts [[buffer(0)]]", src)
        self.assertIn("[[vertex_id]]", src)
        self.assertIn("[[stage_in]]", src)
        self.assertIn("fragment float4 g2_solid_fs", src)
        self.assertIn("fragment G2FSOut g2_mrt_fs", src)
        self.assertIn("float4 c0 [[color(0)]]", src)
        self.assertIn("float4 c1 [[color(1)]]", src)

        # Metal API 3D state tokens required by G2 capture.
        for token in (
            "MTLLoadActionClear",
            "MTLLoadActionDontCare",
            "MTLStoreActionStore",
            "MTLStoreActionDontCare",
            "setDepthStencilState:",
            "setStencilReferenceValue:",
            "setStencilFrontReferenceValue:",
            "backReferenceValue:",
            "setCullMode:",
            "setFrontFacingWinding:",
            "setTriangleFillMode:",
            "drawIndexedPrimitives:",
            "MTLPrimitiveTypeTriangle",
            "MTLIndexTypeUInt16",
            "MTLIndexTypeUInt32",
            "setVertexBuffer:vb offset:0 attributeStride:sizeof(G2Vertex) atIndex:0",
            "colorAttachments[0]",
            "colorAttachments[1]",
            "depthAttachment",
            "stencilAttachment",
            "MTLPixelFormatRGBA8Unorm",
            "MTLPixelFormatBGRA8Unorm",
            "MTLPixelFormatDepth32Float",
            "MTLPixelFormatDepth32Float_Stencil8",
            "MTLPixelFormatDepth16Unorm",
            "newTextureWithDescriptor:td offset:0 bytesPerRow:bytes_per_row",
            "newRenderPipelineStateWithDescriptor:",
            "newDepthStencilStateWithDescriptor:",
            "renderCommandEncoderWithDescriptor:",
            "MTLCompareFunctionLess",
            "MTLCompareFunctionEqual",
            "MTLStencilOperationReplace",
            "MTLStencilOperationKeep",
            "getBytes:",
        ):
            self.assertIn(token, src)

        # Telemetry env vars and structured status tokens.
        for key in (
            "NVMTL_RENDER_BACKEND",
            "NVMTL_RENDER_ALLOW_PROC",
            "NVMTL_NO_NATIVE_RENDER",
            "NVMTL_RENDER_G2",
            "NVMTL_RENDER_G2_ENABLE",
            "NVMTL_RENDER_G2_AIR_NIR",
            "NVMTL_AIR_GRAPHICS_COMPILER",
            "NVMTL_RENDER_PRESENT",
            "NVMTL_RENDER_SHADOW_DIFF",
        ):
            self.assertIn(key, src)
        for token in (
            "gpu_calls=0",
            "state=skipped",
            "state=refused",
            "reason=missing_i_understand_live_gpu",
            "--i-understand-live-gpu",
            "MODE=self-test",
            "MODE=validate-source",
            "fail_closed_to_radv=1",
        ):
            self.assertIn(token, src)

        # Item 297: live command-buffer completion waits are bounded and fail-closed.
        for token in (
            "#include <dispatch/dispatch.h>",
            "PROBE_DEFAULT_WAIT_TIMEOUT_MS 2000u",
            "PROBE_MAX_WAIT_TIMEOUT_MS     10000u",
            "PROBE_EXIT_TIMEOUT            5",
            "--timeout-ms",
            "probe_parse_timeout_ms",
            "probe_wait_semaphore_bounded",
            "addCompletedHandler:",
            "dispatch_semaphore_wait(sem, deadline)",
            "error=command_buffer_timeout",
            "state=timeout",
            "remaining_scenes_skipped=1",
            "g_probe_timed_out",
        ):
            self.assertIn(token, src)
        self.assertNotIn("waitUntilCompleted", src)

        # Live device creation only inside live_main(), reached after the explicit ack gate.
        device_expr = "id<MTLDevice> device = MTLCreateSystemDefaultDevice();"
        self.assertEqual(src.count(device_expr), 1)
        live_def = src.index("static int live_main(const probe_scene_filter *filter)")
        device_call = src.index(device_expr)
        main_def = src.index("int main(int argc, char **argv)")
        ack_gate = src.index("if (!ack_live)")
        main_live_call = src.index("return live_main(&filter);")
        self.assertLess(live_def, device_call)
        self.assertLess(device_call, main_def)
        self.assertLess(main_def, ack_gate)
        self.assertLess(ack_gate, main_live_call)
        # Wave 11 W11-NM3: multi_pipeline_state and vertex_descriptor_stage_in wired into live_main().
        live_body = src[live_def:main_def]
        self.assertIn("run_scene_multi_pipeline_state(", live_body)
        self.assertIn("run_scene_vertex_descriptor_stage_in(", live_body)
        self.assertIn("make_premul_pipeline(", live_body)
        self.assertIn("make_stage_in_pipeline(", live_body)

        # No live driver/system mutation paths or commands in the probe.
        for token in (
            "/Library/GPUBundles",
            "/System/Library",
            "/private/var/",
            "kmutil",
            "renamex_np",
            "nvrm610.conf",
            "codesign",
        ):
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

    def test_scene_filter_offline(self):
        def run(args):
            return subprocess.run(
                [str(self.binary)] + args,
                capture_output=True,
                text=True,
                timeout=15,
                env=clean_env(),
            )

        # --scene comma-separated and repeated.
        r = run(["--dry-run", "--scene", "vbo_triangle,instanced_draw"])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("plan: scene=vbo_triangle", r.stdout)
        self.assertIn("plan: scene=instanced_draw", r.stdout)
        self.assertNotIn("plan: scene=msaa4x_resolve", r.stdout)
        self.assertNotIn("plan: scene=textured_quad", r.stdout)
        r = run(["--dry-run", "--scene", "vbo_triangle", "--scene=instanced_draw"])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("plan: scene=vbo_triangle", r.stdout)
        self.assertIn("plan: scene=instanced_draw", r.stdout)

        # --skip-scene removes a scene; skip wins over include.
        r = run(["--dry-run", "--skip-scene", "msaa4x_resolve"])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertNotIn("plan: scene=msaa4x_resolve", r.stdout)
        self.assertIn("plan: scene=vbo_triangle", r.stdout)
        self.assertIn("plan: scene=failclosed_msaa2x", r.stdout)
        r = run(["--dry-run", "--scene", "vbo_triangle,instanced_draw",
                 "--skip-scene", "instanced_draw"])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("plan: scene=vbo_triangle", r.stdout)
        self.assertNotIn("plan: scene=instanced_draw", r.stdout)

        # indexed_quad selection emits both u16/u32 plan lines.
        r = run(["--dry-run", "--scene", "indexed_quad"])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("variant=u16", r.stdout)
        self.assertIn("variant=u32", r.stdout)
        self.assertNotIn("plan: scene=vbo_triangle", r.stdout)

        # Unknown / empty / missing scene names fail with exit 2 before touching Metal.
        for args, needle in (
            (["--live", "--i-understand-live-gpu", "--scene", "bogus"], "unknown scene"),
            (["--dry-run", "--skip-scene", "bogus"], "unknown scene"),
            (["--dry-run", "--scene", "vbo_triangle,"], "empty or overlong"),
            (["--dry-run", "--skip-scene", ""], "empty scene list"),
            (["--dry-run", "--scene"], "requires a scene name"),
            (["--live", "--i-understand-live-gpu", "--skip-scene"], "requires a scene name"),
        ):
            r = run(args)
            self.assertEqual(r.returncode, 2, args)
            self.assertIn(needle, r.stderr)
            self.assertNotIn("MODE=live", r.stdout)
            self.assertNotIn("gpu_calls=1", r.stdout)

        # Offline --self-test covers the filter parser/selection logic.
        r = run(["--self-test"])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("state=ok", r.stdout)

    def test_offline_modes_never_touch_metal(self):
        for args, tokens in (
            (["--help"], ["--dry-run", "--self-test", "--validate-source", "--live",
                          "--i-understand-live-gpu", "--help"]),
            (["--dry-run"], ["MODE=dry-run", "gpu_calls=0", "state=skipped",
                             "plan: timeout_ms=2000 timeout_max_ms=10000 timeout_fail_closed=1",
                             "scene=vbo_triangle", "scene=indexed_quad", "variant=u16",
                             "variant=u32", "scene=depth_d32f_overlap", "scene=stencil_mrt",
                             "scene=failclosed_d16_depth", "format=RGBA8Unorm",
                             "format=BGRA8Unorm", "depth=Depth32Float",
                             "depth=Depth32Float_Stencil8", "load=clear_depth_stencil",
                             "depth=Depth16Unorm", "unsupported_depth_format=1", "mrt=2",
                             "scene=textured_quad", "texture=linear",
                             "scene=msaa4x_resolve", "sample_count=4", "msaa=4x",
                             "resolve=RGBA8Unorm", "store=MultisampleResolve",
                             "scene=multipass_two_pass", "passes=2", "encoders=2",
                             "multipass=NVMTL_RENDER_G2_default_on",
                             "multipass_kill_switch=NVMTL_RENDER_MULTIPASS=0",
                             "present=NVMTL_RENDER_PRESENT=1",
                             "scene=iosurface_vbo_triangle", "scene=iosurface_textured_load",
                             "scene=multi_pipeline_state", "pipeline_switches=1",
                             "state_switches=2", "draw0=opaque", "draw1=premul_alpha",
                             "scene=vertex_descriptor_stage_in", "vertex_descriptor=1",
                             "layout=interleaved", "attrs=float3_pos+uchar4_normalized_color",
                             "step=per_vertex", "step_rate=1",
                             "scene=depth_d16_overlap", "depth_format_native=1",
                             "scene=indexed_u16_u32_draw", "base_vertex=1",
                             "scene=instanced_draw", "instance_count=3",
                             "scene=srgb_and_rgba16f_formats",
                             "formats=BGRA8Unorm_sRGB+RGBA16Float",
                             "scene=r8_rg8_mask_sample", "formats=R8Unorm+RG8Unorm",
                             "scene=multipass_rtt_same_cb", "pass1=offscreen_RGBA16Float",
                             "scene=failclosed_depth24s8", "unsupported_depth_format=1",
                             "scene=failclosed_msaa2x", "sample_count=2", "msaa=2x",
                             "unsupported_msaa=1", "fail_closed_to_radv=1",
                             "scene=multipass_three_pass_chain", "passes=3", "encoders=3",
                             "pass2=postprocess_RGBA16Float", "pass3=final_RGBA8",
                             "interpass_barriers=2", "rtt_edges=2",
                             "scene=failclosed_multipass_msaa4x_pass2",
                             "whole_cb_fallback=1",
                             "iosurface=BGRA", "shadow_diff_target=nonzero_color0_va",
                             "air_nir_bridge=NVMTL_RENDER_G2_AIR_NIR=1",
                             "shadow_diff_log=shadow-diff[g2]:",
                             "target=64x64", "pixels=4096"]),
            (["--self-test"], ["MODE=self-test", "gpu_calls=0", "state=ok", "checks="]),
            (["--validate-source"], ["MODE=validate-source", "gpu_calls=0", "state=ok"]),
        ):
            run = subprocess.run(
                [str(self.binary)] + args,
                capture_output=True,
                text=True,
                timeout=15,
                env=clean_env(),
            )
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertEqual(run.stderr, "")
            for tok in tokens:
                self.assertIn(tok, run.stdout)
            self.assertNotIn("MODE=live", run.stdout)
            self.assertNotIn("gpu_calls=1", run.stdout)

        self_ok = re.search(r"checks=(\d+) passed=(\d+)", subprocess.run(
            [str(self.binary), "--self-test"], capture_output=True, text=True, timeout=15,
            env=clean_env()).stdout)
        self.assertIsNotNone(self_ok)
        self.assertEqual(self_ok.group(1), self_ok.group(2))
        self.assertGreater(int(self_ok.group(1)), 16)

    def test_timeout_option_bounds_and_fail_closed_usage(self):
        def run(args):
            return subprocess.run(
                [str(self.binary)] + args,
                capture_output=True,
                text=True,
                timeout=15,
                env=clean_env(),
            )

        # Default bound is reported by dry-run (2000 ms; max 10000 ms; fail-closed).
        r = run(["--dry-run"])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stderr, "")
        self.assertIn("plan: timeout_ms=2000 timeout_max_ms=10000 timeout_fail_closed=1", r.stdout)
        self.assertNotIn("MODE=live", r.stdout)

        # Valid values accepted in both space and '=' form across offline modes.
        for args, token in (
            (["--dry-run", "--timeout-ms", "1"], "plan: timeout_ms=1 "),
            (["--dry-run", "--timeout-ms", "10000"], "plan: timeout_ms=10000 "),
            (["--dry-run", "--timeout-ms=500"], "plan: timeout_ms=500 "),
            (["--self-test", "--timeout-ms", "1500"], "MODE=self-test"),
            (["--validate-source", "--timeout-ms", "1500"], "MODE=validate-source"),
        ):
            r = run(args)
            self.assertEqual(r.returncode, 0, f"args={args} out={r.stdout} err={r.stderr}")
            self.assertEqual(r.stderr, "", f"args={args}")
            self.assertIn(token, r.stdout)
            self.assertIn("gpu_calls=0", r.stdout)
            self.assertNotIn("MODE=live", r.stdout)

        # Invalid values fail closed with exit 2 before any Metal entry point.
        bad_values = ("0", "10001", "-1", "+1", "1x", " 1", "", "1.5",
                      "999999999999999999999999")
        for bad in bad_values:
            for args in (["--dry-run", "--timeout-ms", bad],
                         [f"--dry-run", f"--timeout-ms={bad}"]):
                r = run(args)
                self.assertEqual(r.returncode, 2, f"args={args} out={r.stdout} err={r.stderr}")
                self.assertIn("--timeout-ms must be an integer in 1..10000", r.stderr)
                self.assertNotIn("MODE=live", r.stdout)
                self.assertNotIn("MODE=dry-run", r.stdout)

        for args in (["--dry-run", "--timeout-ms"],
                     ["--dry-run", "--timeout-ms="],
                     ["--dry-run", "--timeout-ms", "--self-test"]):
            r = run(args)
            self.assertEqual(r.returncode, 2, f"args={args} out={r.stdout} err={r.stderr}")
            self.assertIn("--timeout-ms", r.stderr)
            self.assertNotIn("MODE=dry-run", r.stdout)

        # A valid timeout does not weaken the live acknowledgement gate.
        r = run(["--live", "--timeout-ms", "500"])
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        self.assertIn("gpu_calls=0", r.stdout)
        self.assertIn("state=refused", r.stdout)

        # An invalid timeout with --live is a usage error before Metal (no ack supplied).
        r = run(["--live", "--timeout-ms", "0"])
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertIn("--timeout-ms", r.stderr)
        self.assertNotIn("MODE=live", r.stdout)

    def test_dry_run_env_modes(self):
        dry_control = subprocess.run(
            [str(self.binary), "--dry-run"],
            capture_output=True,
            text=True,
            timeout=15,
            env=clean_env(),
        )
        self.assertEqual(dry_control.returncode, 0, dry_control.stderr)
        for tok in (
            "NVMTL_RENDER_BACKEND=(unset)",
            "NVMTL_RENDER_ALLOW_PROC=(unset)",
            "NVMTL_NO_NATIVE_RENDER=(unset)",
            "NVMTL_RENDER_G2=(unset)",
            "NVMTL_RENDER_G2_ENABLE=(unset)",
            "NVMTL_AIR_GRAPHICS_COMPILER=(unset)",
            "render_mode=control",
        ):
            self.assertIn(tok, dry_control.stdout)

        env_optin = clean_env(
            {
                "NVMTL_RENDER_BACKEND": "native",
                "NVMTL_RENDER_ALLOW_PROC": "metal_native_render_g2_probe",
                "NVMTL_NO_NATIVE_RENDER": "0",
                "NVMTL_RENDER_G2": "1",
                "NVMTL_RENDER_G2_AIR_NIR": "1",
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
        for tok in (
            "NVMTL_RENDER_BACKEND=native",
            "NVMTL_RENDER_ALLOW_PROC=metal_native_render_g2_probe",
            "NVMTL_NO_NATIVE_RENDER=0",
            "NVMTL_RENDER_G2=1",
            "NVMTL_AIR_GRAPHICS_COMPILER=nir",
            "NVMTL_RENDER_G2_AIR_NIR=1",
            "render_mode=optin",
        ):
            self.assertIn(tok, dry_optin.stdout)
        self.assertNotIn("MODE=live", dry_optin.stdout)

        # G2 disabled while G1-era vars are set must stay control (default OFF).
        env_g1_only = clean_env(
            {
                "NVMTL_RENDER_BACKEND": "native",
                "NVMTL_RENDER_ALLOW_PROC": "metal_native_render_g2_probe",
                "NVMTL_NO_NATIVE_RENDER": "0",
                "NVMTL_AIR_GRAPHICS_COMPILER": "nir",
            }
        )
        dry_g1 = subprocess.run(
            [str(self.binary), "--dry-run"],
            capture_output=True,
            text=True,
            timeout=15,
            env=env_g1_only,
        )
        self.assertEqual(dry_g1.returncode, 0, dry_g1.stderr)
        self.assertIn("render_mode=control", dry_g1.stdout)

        env_alias = dict(env_optin)
        del env_alias["NVMTL_RENDER_G2"]
        env_alias["NVMTL_RENDER_G2_ENABLE"] = "1"
        dry_alias = subprocess.run(
            [str(self.binary), "--dry-run"],
            capture_output=True,
            text=True,
            timeout=15,
            env=env_alias,
        )
        self.assertEqual(dry_alias.returncode, 0, dry_alias.stderr)
        self.assertIn("NVMTL_RENDER_G2_ENABLE=1", dry_alias.stdout)
        self.assertIn("render_mode=optin", dry_alias.stdout)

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
        self.assertIn("NVMTL_NO_NATIVE_RENDER=1", dry_kill.stdout)
        self.assertIn("render_mode=control", dry_kill.stdout)

    def test_live_requires_explicit_ack_and_usage_errors(self):
        refused = subprocess.run(
            [str(self.binary), "--live"],
            capture_output=True,
            text=True,
            timeout=15,
            env=clean_env(),
        )
        self.assertEqual(refused.returncode, 3, refused.stderr)
        self.assertEqual(refused.stderr, "")
        self.assertIn("MODE=live", refused.stdout)
        self.assertIn("gpu_calls=0", refused.stdout)
        self.assertIn("state=refused", refused.stdout)
        self.assertIn("reason=missing_i_understand_live_gpu", refused.stdout)
        self.assertNotIn("MODE=dry-run", refused.stdout)

        for argv in (
            ["--live", "--dry-run"],
            ["--self-test", "--validate-source"],
            ["--dry-run", "--i-understand-live-gpu"],
            ["--self-test", "--i-understand-live-gpu"],
            [],
            ["--bogus"],
        ):
            bad = subprocess.run(
                [str(self.binary)] + argv,
                capture_output=True,
                text=True,
                timeout=15,
                env=clean_env(),
            )
            self.assertEqual(bad.returncode, 2, f"argv={argv} stderr={bad.stderr}")
        bad_arg = subprocess.run(
            [str(self.binary), "--bogus"],
            capture_output=True,
            text=True,
            timeout=15,
            env=clean_env(),
        )
        self.assertRegex(bad_arg.stderr, re.compile(r"unknown argument"))


if __name__ == "__main__":
    unittest.main()
