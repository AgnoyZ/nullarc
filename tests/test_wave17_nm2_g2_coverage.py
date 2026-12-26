#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 17 W17-NM2 (Item 269) offline coverage-probe, contract and C-suite validation.

Strictly offline (zero live GPU / Metal device calls, zero sudo):
  * Source contracts for the 8-fragment-texture/8-sampler cap, additive capture diagnostics,
    frozen I-ALIGN / I-CAP / I-LOADER interfaces and kKextBuild=36.
  * Compiles tools/metal_wave17_coverage_probe.m with xcrun clang -Werror and verifies all
    offline modes (--self-test / --validate-source / --dry-run, gpu_calls=0) under control,
    opt-in and kill-switch environments, --live refusal (rc=3), --scene all/filter/--skip-scene,
    and unknown-scene usage errors (rc=2).
  * Extracts the embedded MSL shader source and checks structural balance; if the offline
    `xcrun metal` compiler is installed it also compiles the MSL (no GPU execution).
  * Compiles and runs tests/test_wave17_nm2_g2_coverage.c under ASan + UBSan (nice -n 15).
"""
from __future__ import annotations

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src" / "nmplugin"
PROBE_SRC = ROOT / "tools" / "metal_wave17_coverage_probe.m"
TEST_C = ROOT / "tests" / "test_wave17_nm2_g2_coverage.c"
DOC = ROOT / "docs" / "wave17-nm2-g2-coverage-matrix.md"


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8")


def clean_env(extra: dict[str, str] | None = None) -> dict[str, str]:
    env = {k: v for k, v in os.environ.items() if not k.startswith("NVMTL_")}
    if extra:
        env.update(extra)
    return env


def nice_argv(argv: list[str]) -> list[str]:
    n = shutil.which("nice")
    return (["nice", "-n", "15"] + argv) if n else argv


def extract_msl(src: str) -> str:
    start = src.index("static NSString *const kProbeShaderSource =")
    in_str = False
    esc = False
    end = len(src)
    for i in range(start, len(src)):
        ch = src[i]
        if in_str:
            if esc:
                esc = False
            elif ch == "\\":
                esc = True
            elif ch == '"':
                in_str = False
        else:
            if ch == '"':
                in_str = True
            elif ch == ";":
                end = i
                break
    body = src[start:end]
    # Objective-C concatenated literals: only the first piece carries the '@' prefix.
    parts = re.findall(r'@?"((?:\\.|[^"\\])*)"', body)
    if not parts:
        raise AssertionError("no Objective-C string literals found in kProbeShaderSource")
    out = []
    for p in parts:
        out.append(
            p.replace("\\n", "\n").replace('\\"', '"').replace("\\\\", "\\").replace("\\t", "\t")
        )
    return "".join(out)


class Wave17NM2ContractTests(unittest.TestCase):
    def test_fragment_texture_cap_raised_to_8(self) -> None:
        g2h = read(SRC / "nvmtl_native_render_g2.h")
        self.assertIn("#define NVMTL_G2_MAX_FRAG_TEXTURES              8u", g2h)
        self.assertIn("#define NVMTL_G2_MAX_FRAG_SAMPLERS              8u", g2h)
        self.assertIn("NVMTL_G2_MAX_FRAG_TEX_SLOTS", g2h)
        rt = read(SRC / "nvmtl_native_render_g2_runtime.h")
        self.assertIn("#define NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES    8u", rt)
        self.assertIn("#define NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS    8u", rt)
        self.assertIn("#define NVMTL_G2_RUNTIME_MAX_FRAG_SLOTS", rt)
        g2c = read(SRC / "nvmtl_native_render_g2.c")
        self.assertIn("pass->n_frag_textures > NVMTL_G2_MAX_FRAG_TEXTURES", g2c)
        self.assertIn("pass->n_frag_samplers > NVMTL_G2_MAX_FRAG_SAMPLERS", g2c)
        self.assertIn("NVMTL_G2_MAX_FRAG_TEX_SLOTS", g2c)
        rc = read(SRC / "nvmtl_native_render_g2_runtime.c")
        self.assertIn("nvmtl_g1_tex_slot_binding slot_map[NVMTL_G2_RUNTIME_MAX_FRAG_SLOTS]", rc)
        self.assertIn("requires 1..8 textures + 0..8 samplers", rc)
        self.assertIn("_Static_assert(NVMTL_G2_MAX_FRAG_TEXTURES == NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES", rc)
        self.assertIn("_Static_assert(NVMTL_G2_RUNTIME_MAX_FRAG_SLOTS * NVMTL_GFX11_TEX_DESC_BYTES <=", rc)

    def test_additive_capture_diagnostics(self) -> None:
        rt = read(SRC / "nvmtl_native_render_g2_runtime.h")
        # I-CAP frozen signatures intact.
        self.assertIn("uint64_t nvmtl_g2_runtime_capture_ineligible_mask(const nvmtl_g2_runtime_capture *cap);", rt)
        self.assertIn("uint32_t nvmtl_g2_runtime_last_fail_mask(const nvmtl_g2_runtime_capture *cap);", rt)
        # Additive diagnostic API + named sub-reasons.
        self.assertIn("uint64_t nvmtl_g2_runtime_capture_diag_reasons(const nvmtl_g2_runtime_capture *cap);", rt)
        self.assertIn("const char *nvmtl_g2_runtime_capture_diag_name(uint32_t bit_index);", rt)
        self.assertIn("size_t nvmtl_g2_runtime_capture_format_diag(const nvmtl_g2_runtime_capture *cap,", rt)
        for tok in (
            "NVMTL_G2_CAP_DIAG_CUSTOM_SAMPLE_POS",
            "NVMTL_G2_CAP_DIAG_RT_ARRAY",
            "NVMTL_G2_CAP_DIAG_VISIBILITY_BUF",
            "NVMTL_G2_CAP_DIAG_COUNTER_BUF",
            "NVMTL_G2_CAP_DIAG_PRIOR_RADV_ENCODER",
            "NVMTL_G2_CAP_DIAG_IOSURFACE_TILING",
            "NVMTL_G2_CAP_DIAG_TESS_FBFETCH_STORAGE",
            "NVMTL_G2_CAP_DIAG_NON2D_OR_MIP_TEX",
            "NVMTL_G2_CAP_DIAG_FRAG_TEX_SLOT_OOB",
            "NVMTL_G2_CAP_DIAG_FRAG_SAMP_SLOT_OOB",
            "NVMTL_G2_CAP_DIAG_SAMPLER_COMPARE_RANGE",
            "NVMTL_G2_CAP_DIAG_COLOR_STORE_ACTION",
            "NVMTL_G2_CAP_DIAG_DEPTH_STORE_RESOLVE",
            "NVMTL_G2_CAP_DIAG_STENCIL_STORE_RESOLVE",
            "NVMTL_G2_CAP_DIAG_SUBRESOURCE_STATE",
        ):
            self.assertIn(tok, rt)
        rc = read(SRC / "nvmtl_native_render_g2_runtime.c")
        self.assertIn("g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_CUSTOM_SAMPLE_POS)", rc)
        self.assertIn("g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_DEPTH_STORE_RESOLVE)", rc)
        self.assertIn("g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE, NVMTL_G2_CAP_DIAG_FRAG_TEX_SLOT_OOB)", rc)
        self.assertIn('"nvmtl-g2: capture latch mask=0x%llx %s"', rc)
        self.assertIn('"capture marked ineligible %s"', rc)
        self.assertIn('"depth attachment dims mismatch color (depth=%ux%u color=%ux%u)"', rc)
        self.assertIn("NVMTL_G2_ENV_LOG", rc)
        # Only the latch helper may touch ineligible_mask |=.
        raw = [ln.strip() for ln in rc.splitlines() if "ineligible_mask |=" in ln]
        self.assertEqual(raw, ["cap->ineligible_mask |= mask;"])

    def test_frozen_contracts_and_loader_optin(self) -> None:
        rc = read(SRC / "nvmtl_native_render_g2_runtime.c")
        # I-ALIGN: planner still reports align 256 / sw 0 / pitch*height for 1x color.
        self.assertIn("out->align_bytes = NVMTL_GFX11_RT_BASE_ALIGN; /* 256 */", rc)
        self.assertIn("out->sw_mode = NVMTL_G2_ADDR_SW_LINEAR;", rc)
        self.assertIn("out->pitch_bytes = (uint32_t)pitch;", rc)
        # I-LOADER: FC / GFX_TEX_EXT remain opt-in exact "1".
        lc = read(SRC / "nvmtl_air_nir_loader.c")
        self.assertIn("NVMTL_AIR_NIR_ENV_FC", lc)
        self.assertIn("NVMTL_AIR_NIR_ENV_GFX_TEX_EXT", lc)
        self.assertIn("gfx_tex_ext_env[0] == '1' && gfx_tex_ext_env[1] == '\\0'", lc)
        # kKextBuild remains 36.
        tables = read(ROOT / "src" / "phxbringup" / "v2" / "PhxV2Tables.h")
        m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "36")

    def test_probe_source_contract(self) -> None:
        src = read(PROBE_SRC)
        self.assertIn("SPDX-License-Identifier: MIT", src)
        self.assertIn("#import <Metal/Metal.h>", src)
        self.assertIn("#import <Foundation/Foundation.h>", src)
        self.assertNotIn("#import <AppKit", src)
        for scene in (
            "mrt4_clear_blend", "vfmt_matrix", "compare_sampler_shadow", "texture2d_array_sample",
            "linestrip_prim", "point_sprite_coord", "instanced_base_instance", "fc_shader",
            "gfx_tex_ext_formats", "mrt3_depth_stencil", "fc_matrix",
        ):
            self.assertIn(f'"{scene}"', src)
        for tok in (
            "MTLPixelFormatBGRA8Unorm_sRGB", "MTLPixelFormatRGBA16Float", "MTLPixelFormatR8Unorm",
            "MTLLoadActionClear", "MTLBlendFactorSourceAlpha", "MTLColorWriteMaskRed",
            "MTLVertexFormatHalf2", "MTLVertexFormatHalf3", "MTLVertexFormatHalf4",
            "MTLVertexFormatShort2", "MTLVertexFormatShort3", "MTLVertexFormatShort4",
            "MTLVertexFormatShort2Normalized", "MTLVertexFormatShort3Normalized", "MTLVertexFormatShort4Normalized",
            "MTLVertexFormatUShort2Normalized", "MTLVertexFormatUChar3Normalized",
            "MTLVertexFormatInt4", "MTLVertexFormatUInt4",
            "depth2d<float>", "sample_compare(samp, in.uv, 0.5)", "MTLCompareFunctionLess",
            "MTLCompareFunctionLessEqual", "texture2d_array<float>", "MTLTextureType2DArray",
            "MTLPrimitiveTypeLineStrip", "MTLPrimitiveTypePoint", "[[point_size]]", "[[point_coord]]",
            "instanceCount:3 baseInstance:5", "[[instance_id]]", "[[base_instance]]",
            "[[function_constant(0)]]", "MTLFunctionConstantValues", "constantValues:fc_false",
            # Wave 18B (Item 272) opt-in fc_matrix scene: bool+int32+float+float4 FCs with
            # is_function_constant_defined across VS+PS, explicit --scene fc_matrix only.
            "fc_matrix", "w17_vs_fc_matrix", "w17_fs_fc_matrix",
            "kFcMatrixVsEnable [[function_constant(4)]]", "kFcMatrixVsScale [[function_constant(5)]]",
            "kFcMatrixPsGain [[function_constant(6)]]", "kFcMatrixPsTint [[function_constant(7)]]",
            "is_function_constant_defined(kFcMatrixVsEnable)",
            "is_function_constant_defined(kFcMatrixVsScale)",
            "is_function_constant_defined(kFcMatrixPsGain)",
            "is_function_constant_defined(kFcMatrixPsTint)",
            "MTLDataTypeBool", "MTLDataTypeInt", "MTLDataTypeFloat", "MTLDataTypeFloat4",
            "kProbeOptInSceneMeta", "probe_scene_is_opt_in",
            "MTLPixelFormatR16Float", "MTLPixelFormatRG16Float", "MTLPixelFormatR32Float",
            "MTLPixelFormatBGR10A2Unorm", "MTLPixelFormatDepth32Float", "MTLPixelFormatDepth16Unorm",
            "MTLPixelFormatDepth32Float_Stencil8", "NVMTL_RENDER_G2_LOG",
            "NVMTL_AIR_COMPILER_FC", "NVMTL_AIR_COMPILER_GFX_TEX_EXT",
            "NVMTL_RENDER_SHADOW_DIFF", "gpu_calls=0", "i-understand-live-gpu", "--scene",
            "--skip-scene", "MODE=self-test", "MODE=validate-source", "MODE=dry-run",
        ):
            self.assertIn(tok, src)
        # Wave 17B (Item 269) probe fixes: stage_in structs for all 28 vertex-format functions, data-dependent
        # MRT returns (avoiding constant inline-struct aggregate AIR), reference-first compare-sampler
        # expectations, and fc_false/fc_true split into separate command buffers.
        self.assertNotIn("vertex W17VSOut w17_vs_h2(half2 a [[attribute(0)]]", src)
        self.assertIn("vertex W17VSOut w17_vs_h2(W17VfmtIn_w17_vs_h2 in [[stage_in]])", src)
        self.assertIn("(in.c0.w > 0.5) ? 1.0 : 0.0", src)
        self.assertIn("0.5 < 0.75 true (right white)", src)
        fc_idx = src.index("static int run_scene_fc(")
        fc_body = src[fc_idx:src.index("static int run_scene_tex_ext(", fc_idx)]
        loop_idx = fc_body.index("for (int which = 0; which < 2; which++)")
        self.assertIn("id<MTLCommandBuffer> cb = [queue commandBuffer];", fc_body[loop_idx:])
        self.assertLess(fc_body.index("for (int which = 0; which < 2; which++)"),
                        fc_body.index("id<MTLCommandBuffer> cb = [queue commandBuffer];"),
                        "fc_false/fc_true must each commit their own command buffer")

    def test_probe_msl_source_structure(self) -> None:
        src = read(PROBE_SRC)
        msl = extract_msl(src)
        self.assertIn("#include <metal_stdlib>", msl)
        self.assertIn("using namespace metal;", msl)
        self.assertEqual(msl.count("{"), msl.count("}"), "MSL brace balance")
        self.assertEqual(msl.count("("), msl.count(")"), "MSL paren balance")
        vertex_lines = [ln for ln in msl.splitlines() if ln.startswith("vertex ")]
        fragment_lines = [ln for ln in msl.splitlines() if ln.startswith("fragment ")]
        self.assertGreaterEqual(len(vertex_lines), 30, "MSL vertex function count")
        self.assertGreaterEqual(len(fragment_lines), 10, "MSL fragment function count")
        for fn in (
            "w17_vs(", "w17_fs_solid", "w17_fs_mrt4", "w17_fs_mrt3", "w17_vs_point", "w17_fs_point",
            "w17_vs_base_inst", "w17_fs_fc", "w17_vs_fc_matrix", "w17_fs_fc_matrix",
            "w17_fs_tex2d", "w17_fs_tex2d_array", "w17_fs_compare",
            "w17_fs_depth", "w17_vs_h2", "w17_vs_s4", "w17_vs_sn3", "w17_vs_usn4", "w17_vs_ucn3",
            "w17_vs_i4", "w17_vs_u4", "w17_fs_passthrough",
        ):
            self.assertIn(fn, msl)
        for tok in (
            "constant bool kFcMatrixVsEnable [[function_constant(4)]];",
            "constant int kFcMatrixVsScale [[function_constant(5)]];",
            "constant float kFcMatrixPsGain [[function_constant(6)]];",
            "constant float4 kFcMatrixPsTint [[function_constant(7)]];",
            "is_function_constant_defined(kFcMatrixVsEnable)",
            "is_function_constant_defined(kFcMatrixVsScale)",
            "is_function_constant_defined(kFcMatrixPsGain)",
            "is_function_constant_defined(kFcMatrixPsTint)",
        ):
            self.assertIn(tok, msl)
        # Regression (Wave 18B live): function_constant indices must be unique across the shared MSL library
        # source (fc_shader kFcUseAlt=0, fc_matrix bool/int32/float/float4=4..7). Duplicate indices fail Metal
        # shader compilation at runtime with "function_constant has a duplicate index".
        msl_code = re.sub(r"/\*.*?\*/", "", msl, flags=re.S)
        msl_code = re.sub(r"//[^\n]*", "", msl_code)
        fc_indices = [int(m) for m in re.findall(r"\[\[function_constant\((\d+)\)\]\]", msl_code)]
        self.assertEqual(sorted(fc_indices), [0, 4, 5, 6, 7],
                         f"unexpected MSL function_constant index set: {fc_indices}")
        fcm_idx = src.index("static int run_scene_fc_matrix(")
        fcm_body = src[fcm_idx:src.index("static int run_scene_tex_ext(", fcm_idx)]
        for idx_tok in ("atIndex:4", "atIndex:5", "atIndex:6", "atIndex:7"):
            self.assertIn(idx_tok, fcm_body)
        # Every vertex-format function uses a named [[stage_in]] struct (valid runtime Metal MSL).
        for fn in (
            "w17_vs_h2", "w17_vs_h3", "w17_vs_s2", "w17_vs_s3", "w17_vs_s4",
            "w17_vs_sn2", "w17_vs_sn3", "w17_vs_sn4", "w17_vs_us2", "w17_vs_us3", "w17_vs_us4",
            "w17_vs_usn2", "w17_vs_usn3", "w17_vs_usn4", "w17_vs_uc2", "w17_vs_uc3", "w17_vs_uc4",
            "w17_vs_ucn2", "w17_vs_ucn3", "w17_vs_ucn4", "w17_vs_i1", "w17_vs_i2", "w17_vs_i3",
            "w17_vs_i4", "w17_vs_u1", "w17_vs_u2", "w17_vs_u3", "w17_vs_u4",
        ):
            self.assertIn(f"struct W17VfmtIn_{fn} {{", msl)
            self.assertIn(f"vertex W17VSOut {fn}(W17VfmtIn_{fn} in [[stage_in]]) {{", msl)
        # If the offline Metal compiler is present, compile the extracted MSL (no GPU needed).
        metal = shutil.which("xcrun")
        has_metal = False
        if metal:
            probe = subprocess.run([metal, "-f", "metal"], capture_output=True, text=True, timeout=30)
            has_metal = probe.returncode == 0 and probe.stdout.strip() != ""
        if has_metal:
            with tempfile.TemporaryDirectory(prefix="w17-nm2-msl-") as td:
                src_path = Path(td) / "w17.metal"
                air_path = Path(td) / "w17.air"
                src_path.write_text(msl, encoding="utf-8")
                comp = subprocess.run(
                    nice_argv([metal, "metal", "-std=metal3.0", "-c", str(src_path), "-o", str(air_path)]),
                    capture_output=True, text=True, timeout=120,
                )
                self.assertEqual(comp.returncode, 0, f"xcrun metal failed: {comp.stderr[:1200]}")

    def test_probe_compiles_and_offline_modes(self) -> None:
        with tempfile.TemporaryDirectory(prefix="w17-nm2-probe-") as td:
            exe = Path(td) / "metal_wave17_coverage_probe"
            comp = subprocess.run(
                nice_argv([
                    "xcrun", "clang", "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-framework", "Metal", "-framework", "Foundation",
                    str(PROBE_SRC), "-o", str(exe),
                ]),
                capture_output=True, text=True, timeout=180,
            )
            self.assertEqual(comp.returncode, 0, f"probe compile failed: {comp.stderr[:1200]}")

            def run(*args: str, env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
                return subprocess.run(
                    nice_argv([str(exe), *args]), cwd=str(ROOT), capture_output=True, text=True,
                    timeout=60, env=env if env is not None else clean_env(),
                )

            envs = [
                clean_env(),
                clean_env({
                    "NVMTL_RENDER_BACKEND": "native",
                    "NVMTL_RENDER_ALLOW_PROC": "metal_wave17_coverage_probe",
                    "NVMTL_RENDER_G2": "1",
                    "NVMTL_AIR_GRAPHICS_COMPILER": "nir",
                    "NVMTL_AIR_COMPILER_FC": "1",
                    "NVMTL_AIR_COMPILER_GFX_TEX_EXT": "1",
                    "NVMTL_RENDER_SHADOW_DIFF": "1",
                    "NVMTL_RENDER_G2_LOG": "1",
                }),
                clean_env({"NVMTL_NO_NATIVE_RENDER": "1"}),
            ]
            for env in envs:
                st = run("--self-test", env=env)
                self.assertEqual(st.returncode, 0, st.stdout + st.stderr)
                self.assertIn("MODE=self-test gpu_calls=0 state=ok", st.stdout)
                vs = run("--validate-source", env=env)
                self.assertEqual(vs.returncode, 0, vs.stdout + vs.stderr)
                self.assertIn("MODE=validate-source gpu_calls=0 state=ok", vs.stdout)
                dr = run("--dry-run", env=env)
                self.assertEqual(dr.returncode, 0, dr.stdout + dr.stderr)
                self.assertIn("MODE=dry-run gpu_calls=0", dr.stdout)
                self.assertEqual(dr.stdout.count("plan: scene="), 10)

            # --live without acknowledgement: rc=3, gpu_calls=0, refused.
            live = run("--live")
            self.assertEqual(live.returncode, 3, live.stdout + live.stderr)
            self.assertIn("gpu_calls=0", live.stdout)
            self.assertIn("state=refused", live.stdout)

            # --scene all / specific / --skip-scene filtering.
            dr_all = run("--dry-run", "--scene", "all")
            self.assertEqual(dr_all.returncode, 0)
            self.assertEqual(dr_all.stdout.count("plan: scene="), 10)
            dr_one = run("--dry-run", "--scene", "fc_shader")
            self.assertEqual(dr_one.returncode, 0)
            self.assertEqual(dr_one.stdout.count("plan: scene="), 1)
            self.assertIn("plan: scene=fc_shader", dr_one.stdout)
            self.assertIn("requires=NVMTL_AIR_COMPILER_FC=1", dr_one.stdout)
            dr_skip = run("--dry-run", "--skip-scene", "vfmt_matrix")
            self.assertEqual(dr_skip.returncode, 0)
            self.assertEqual(dr_skip.stdout.count("plan: scene="), 9)
            self.assertNotIn("plan: scene=vfmt_matrix", dr_skip.stdout)
            dr_csv = run("--dry-run", "--scene", "mrt4_clear_blend,compare_sampler_shadow")
            self.assertEqual(dr_csv.returncode, 0)
            self.assertEqual(dr_csv.stdout.count("plan: scene="), 2)
            # Wave 18B (Item 272): fc_matrix is opt-in only — absent from default/all runs, runnable explicitly.
            self.assertNotIn("plan: scene=fc_matrix", dr.stdout)
            self.assertNotIn("plan: scene=fc_matrix", dr_all.stdout)
            dr_fcm = run("--dry-run", "--scene", "fc_matrix")
            self.assertEqual(dr_fcm.returncode, 0, dr_fcm.stdout + dr_fcm.stderr)
            self.assertEqual(dr_fcm.stdout.count("plan: scene="), 1)
            self.assertIn("plan: scene=fc_matrix", dr_fcm.stdout)
            self.assertIn("requires=NVMTL_AIR_COMPILER_FC=1", dr_fcm.stdout)
            self.assertIn("opt_in=1", dr_fcm.stdout)
            dr_fcm_csv = run("--dry-run", "--scene", "fc_matrix,fc_shader")
            self.assertEqual(dr_fcm_csv.returncode, 0)
            self.assertEqual(dr_fcm_csv.stdout.count("plan: scene="), 2)
            self.assertIn("plan: scene=fc_matrix", dr_fcm_csv.stdout)
            self.assertIn("plan: scene=fc_shader", dr_fcm_csv.stdout)
            dr_fcm_optin = run("--dry-run", "--scene", "fc_matrix", env=envs[1])
            self.assertEqual(dr_fcm_optin.returncode, 0)
            self.assertEqual(dr_fcm_optin.stdout.count("plan: scene="), 1)
            self.assertIn("plan: scene=fc_matrix", dr_fcm_optin.stdout)
            bad = run("--dry-run", "--scene", "no_such_scene")
            self.assertEqual(bad.returncode, 2)
            bad2 = run("--dry-run", "--skip-scene", "all")
            self.assertEqual(bad2.returncode, 2)
            bad3 = run("--dry-run", "--live")
            self.assertEqual(bad3.returncode, 2)

    def test_c_suite_compiles_and_passes_under_asan_ubsan(self) -> None:
        with tempfile.TemporaryDirectory(prefix="w17-nm2-c-") as td:
            exe = Path(td) / "test_wave17_nm2_g2_coverage"
            sources = [
                "nvmtl_native_render_g2_runtime.c", "nvmtl_native_render_g2.c",
                "nvmtl_pm4_gfx11_render_ext.c", "nvmtl_native_render_g1_runtime.c",
                "nvmtl_native_iosurface_vmidb.c", "nvmtl_native_render_g1_plan.c",
                "nvmtl_native_render_g1_exec.c", "nvmtl_air_nir_loader.c",
                "nvmtl_pm4_gfx11_render.c", "nvmtl_pm4_gfx11_tex.c", "nvmtl_pm4_compute.c",
                "nvmtl_native_async.c", "nvmtl_native_runtime.c",
                "nvmtl_g2_pipeline_shape.c",
                "nvmtl_g2_backend_ops.c",
                "nvmtl_g2_runtime_adapter.c",
                "nvmtl_g2_shape_fb_map.c",
            ]
            comp = subprocess.run(
                nice_argv([
                    "xcrun", "clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-Isrc/nmplugin", str(TEST_C),
                    *[str(SRC / s) for s in sources], "-lm", "-o", str(exe),
                ]),
                capture_output=True, text=True, timeout=300, cwd=str(ROOT),
            )
            self.assertEqual(comp.returncode, 0, f"C test compile failed: {comp.stderr[:1500]}")
            env = clean_env({"ASAN_OPTIONS": "detect_leaks=0"})
            run = subprocess.run(
                nice_argv([str(exe)]), capture_output=True, text=True, timeout=180, cwd=str(ROOT), env=env,
            )
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("test_wave17_nm2_g2_coverage:", run.stdout)
            self.assertIn("0 failed", run.stdout)
            self.assertNotIn("FAIL", run.stdout + run.stderr)

    def test_doc_present_and_scoped(self) -> None:
        self.assertTrue(DOC.exists(), "docs/wave17-nm2-g2-coverage-matrix.md must exist")
        doc = read(DOC)
        for tok in (
            "W17-NM2", "Item 269", "NVMTL_G2_MAX_FRAG_TEXTURES", "8", "NVMTL_RENDER_G2_LOG",
            "custom_sample_pos", "depth_store_resolve", "tess_fbfetch_storage", "non2d_or_mip_tex",
            "frag_tex_slot_oob", "iosurface_tiling", "mrt4_clear_blend", "vfmt_matrix",
            "compare_sampler_shadow", "texture2d_array_sample", "linestrip_prim", "point_sprite_coord",
            "instanced_base_instance", "fc_shader", "gfx_tex_ext_formats", "mrt3_depth_stencil",
            "I-ALIGN", "I-CAP", "I-LOADER", "kKextBuild=36", "offline",
        ):
            self.assertIn(tok, doc)


if __name__ == "__main__":
    unittest.main()
