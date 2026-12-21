#!/usr/bin/env python3
"""Gate Stage 3 Phase 12: graphics VS/PS coverage sprint + texture2d_array runtime opt-in wiring.

Always-on (no-Mesa) tests verify:
  * air_nir_frontend.c / air_nir_compiler.c / air_nir_internal.h / air_nir_dylib.c carry the Phase 12
    lowerings: VS air.vertex_input descriptor-table fetch, [[sample_mask_in]]/[[depth]]/[[sample_mask]],
    MRT0..7 per-nibble col_format/cb_mask/color_mask, 32-entry SPI_PS_INPUT_CNTL, up to 32 VS/PS
    outputs/inputs, air.pack.unorm.rgb565.v3f16, air.sample_texture_2d_grad, 8-bit ALU promotion
    (PASS_BIT_SIZE) and the VS slot kind NULLARC_AIR_NIR_SLOT_VERTEX_INPUT_TABLE;
  * non-2D texture kinds (texture3d/texturecube/texture1d/array_ref/texture2d_ms/texture_buffer),
    imageblock, tessellation patch shaders and MRT1-only + discard stay fail-closed in the front end;
  * the loader keeps its pre-dlopen texture2d_array refusal when NVMTL_AIR_COMPILER_TEX is unset/0 and
    accepts NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY only under NVMTL_AIR_COMPILER_TEX=1;
  * the GFX11 2D-array T# builder (TYPE 13, DEPTH = array_len - 1, max 8192 layers, canonical pitch),
    native_async array slot handling, native_abi arrayed-image facts/masks and the AIR-only runtime
    commit guard are present and default-off;
  * Phase 12 hand-written MIT synthetic fixtures exist, carry SPDX-License-Identifier: MIT, and are
    well formed (VS stage_in, MRT3, depth+sample_mask, 20 PS inputs, rgb565 pack, grad sample, 2D-array
    compute module);
  * Makefile Phase 12 targets exist, the phase12 dry-run skips cleanly without Mesa, and the new test
    is wired into the default test target;
  * ABI/label/build invariants hold (MAX_LABELS 8192, Compute ABI v1, Graphics ABI v2, kKextBuild 36);
  * ASan/UBSan C unit suites (test_air_nir_loader, test_native_compute_backend) pass;
  * Strict RAW-text privacy audit across Phase 12 files (zero proprietary markers, user paths, or
    cache paths) and the Phase 12 doc carries the required coverage and fail-closed notes.

When MESA_DIR and MESA_BUILD are set, builds libnullarc_air_nir.dylib + air_nir_phase1 and verifies:
  * nm -gU exports ONLY the exact 6 ABI symbols (3 compute v1 + 3 graphics v2);
  * otool -L links ONLY the exact 3 system libraries (/usr/lib/{libc++.1,libSystem.B,libz.1}.dylib);
  * every Phase 12 graphics fixture compiles G2/G4 through air_nir_phase1 and through the runtime
    graphics loader (NVMTL_AIR_GRAPHICS_COMPILER=nir) with exact ISA parity and expected SPI metadata;
  * phase12_tex2d_array_f32.ll fails closed with TEX unset/0 (rc=-6, dlopen_ok=0) and compiles with
    NVMTL_AIR_COMPILER_TEX=1 to Wave32 GFX11 ISA with exact dword-for-dword parity against phase1;
  * texture3d/texturecube/texture1d/texture2d_ms/texture_buffer variants fail closed even with TEX=1;
  * MRT1-only + discard and textured PS without --allow-textures fail closed as unsupported fallbacks.
"""
from pathlib import Path
import os
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
POC_DIR = ROOT / "tools/stage3_air_nir_poc"
FIXTURES = ROOT / "tests/fixtures/stage3_air"
ABI_H = ROOT / "src/nmplugin/nvmtl_air_nir_abi.h"
POC_ABI_H = POC_DIR / "air_nir_abi.h"
LOADER_H = ROOT / "src/nmplugin/nvmtl_air_nir_loader.h"
LOADER_C = ROOT / "src/nmplugin/nvmtl_air_nir_loader.c"
PM4_C = ROOT / "src/nmplugin/nvmtl_pm4_compute.c"
PM4_TEX_H = ROOT / "src/nmplugin/nvmtl_pm4_gfx11_tex.h"
PM4_TEX_C = ROOT / "src/nmplugin/nvmtl_pm4_gfx11_tex.c"
NATIVE_C = ROOT / "src/nmplugin/nvmtl_native_compute.c"
RADV_BINARY_C = ROOT / "src/nmplugin/nvmtl_radv_binary.c"
NATIVE_RUNTIME_C = ROOT / "src/nmplugin/nvmtl_native_runtime.c"
ASYNC_H = ROOT / "src/nmplugin/nvmtl_native_async.h"
ASYNC_C = ROOT / "src/nmplugin/nvmtl_native_async.c"
NATIVE_ABI_H = ROOT / "src/nmplugin/nvmtl_native_abi.h"
NATIVE_DRIVER_H = ROOT / "src/nmplugin/nvmtl_native_driver.h"
VK_H = ROOT / "src/nmplugin/nvmtl_vk.h"
VK_C = ROOT / "src/nmplugin/nvmtl_vk.c"
OBJECTS_M = ROOT / "src/nmplugin/NVMTLObjects.m"
FRONTEND_C = POC_DIR / "air_nir_frontend.c"
COMPILER_C = POC_DIR / "air_nir_compiler.c"
INTERNAL_H = POC_DIR / "air_nir_internal.h"
DYLIB_C = POC_DIR / "air_nir_dylib.c"
DYLIB = POC_DIR / "libnullarc_air_nir.dylib"
DYLIB_BUILD = POC_DIR / "build_dylib.sh"
BUILD_SH = POC_DIR / "build.sh"
PHASE1_BIN = POC_DIR / "air_nir_phase1"
LOADER_TEST_C = ROOT / "tests/test_air_nir_loader.c"
LOADER_BIN = ROOT / "build/tests/test_air_nir_loader"
NATIVE_TEST_C = ROOT / "tests/test_native_compute_backend.c"
NATIVE_TEST_BIN = ROOT / "build/tests/test_native_compute_backend"
PHX_TABLES_H = ROOT / "src/phxbringup/v2/PhxV2Tables.h"
DOC = ROOT / "docs/STAGE3-AIR-NIR-PHASE12-GFX-TEX2DARRAY.md"
MAKEFILE = ROOT / "Makefile"

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")

PHASE12_FIXTURES = [
    "phase12_gfx_vs_vertex_input.ll",
    "phase12_gfx_ps_mrt3.ll",
    "phase12_gfx_ps_mrt_depth_mask.ll",
    "phase12_gfx_ps_many_inputs.ll",
    "phase12_gfx_ps_rgb565_pack.ll",
    "phase12_gfx_ps_grad.ll",
    "phase12_tex2d_array_f32.ll",
]

EXPECTED_SYMBOLS = {
    "_nullarc_air_nir_abi_version",
    "_nullarc_air_nir_compile",
    "_nullarc_air_nir_result_free",
    "_nullarc_air_nir_graphics_abi_version",
    "_nullarc_air_nir_compile_graphics",
    "_nullarc_air_nir_free_graphics_result",
}
ALLOWED_DEPS = {"libc++.1.dylib", "libSystem.B.dylib", "libz.1.dylib"}


def read(p: Path) -> str:
    return p.read_text(encoding="utf-8")


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith("NVMTL_") and k != "NULLARC_AIR_NIR_ENABLE_TEXTURES"}
    if extra:
        env.update(extra)
    return env


def _ensure_bin(bin_path: Path, srcs, cmd) -> Path:
    if bin_path.is_file():
        bm = bin_path.stat().st_mtime
        if all(not p.exists() or p.stat().st_mtime <= bm for p in srcs):
            return bin_path
    bin_path.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(cmd, check=True, cwd=str(ROOT))
    return bin_path


def ensure_loader_bin() -> Path:
    srcs = [LOADER_TEST_C, LOADER_C, LOADER_H, ABI_H, PM4_C, NATIVE_C]
    cmd = [
        "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-Isrc/nmplugin",
        str(LOADER_TEST_C), str(LOADER_C), str(PM4_C), str(NATIVE_C), "-o", str(LOADER_BIN),
    ]
    return _ensure_bin(LOADER_BIN, srcs, cmd)


def ensure_native_bin() -> Path:
    srcs = [NATIVE_TEST_C, PM4_C, PM4_TEX_C, PM4_TEX_H, RADV_BINARY_C, NATIVE_C,
            NATIVE_RUNTIME_C, ASYNC_C, ASYNC_H, LOADER_C, LOADER_H, ABI_H,
            NATIVE_ABI_H, NATIVE_DRIVER_H]
    cmd = [
        "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-Isrc/nmplugin",
        str(NATIVE_TEST_C), str(PM4_C), str(PM4_TEX_C), str(RADV_BINARY_C),
        str(NATIVE_C), str(NATIVE_RUNTIME_C), str(ASYNC_C), str(LOADER_C),
        "-o", str(NATIVE_TEST_BIN),
    ]
    return _ensure_bin(NATIVE_TEST_BIN, srcs, cmd)


def run_loader(args, env_extra=None):
    binp = ensure_loader_bin()
    return subprocess.run([str(binp)] + list(args), capture_output=True, text=True,
                          cwd=str(ROOT), env=clean_env(env_extra))


def parse_kv(line: str):
    out = {}
    diag = None
    idx = line.find(" diag=")
    if idx >= 0:
        diag = line[idx + len(" diag="):]
        line = line[:idx]
    for tok in line.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    if diag is not None:
        out["diag"] = diag
    return out


def parse_compute_output(text: str):
    status = tel = isa = None
    for line in text.splitlines():
        if line.startswith("STATUS "):
            status = parse_kv(line[len("STATUS "):])
        elif line.startswith("TELEMETRY "):
            tel = parse_kv(line[len("TELEMETRY "):])
        elif line.startswith("COMPUTE_ISA "):
            isa = [int(x, 16) for x in line[len("COMPUTE_ISA "):].split()]
    return status, tel, isa


def parse_gfx_output(text: str):
    status = tel = isa = None
    for line in text.splitlines():
        if line.startswith("GFX_STATUS "):
            status = parse_kv(line[len("GFX_STATUS "):])
        elif line.startswith("GFX_TELEMETRY "):
            tel = parse_kv(line[len("GFX_TELEMETRY "):])
        elif line.startswith("GFX_ISA "):
            isa = [int(x, 16) for x in line[len("GFX_ISA "):].split()]
    return status, tel, isa


def run_phase1_isa(fixture: Path, tg, allow_textures: bool, stage: str = ""):
    cmd = [str(PHASE1_BIN), "--dump-isa", f"--fixture={fixture}"]
    if stage:
        cmd.append(f"--stage={stage}")
        cmd.append("--allow-graphics")
    else:
        cmd.append(f"--tg={tg[0]},{tg[1]},{tg[2]}")
        if allow_textures:
            cmd.insert(1, "--allow-textures")
    if stage and allow_textures:
        cmd.append("--allow-textures")
    r = subprocess.run(cmd, capture_output=True, text=True, cwd=str(ROOT))
    if r.returncode != 0:
        raise AssertionError(f"air_nir_phase1 failed on {fixture.name}: {r.stdout}\n{r.stderr}")
    isa_part = r.stdout.split("---- ISA")[1]
    if "G4 " in isa_part:
        isa_part = isa_part.split("G4 ")[0]
    words = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{8})", isa_part)]
    return words, r.stdout


class Phase12ContractTests(unittest.TestCase):
    def test_frontend_and_compiler_phase12_lowerings_present(self):
        fe = read(FRONTEND_C)
        comp = read(COMPILER_C)
        ih = read(INTERNAL_H)
        dylib = read(DYLIB_C)
        abi = read(ABI_H)
        for needle in (
            "AIR_ARG_VERTEX_INPUT",
            "AIR_ARG_SAMPLE_MASK_IN",
            "AIR_OUT_DEPTH",
            "AIR_OUT_SAMPLE_MASK",
            'md_has_key(anode, "air.vertex_input")',
            'md_has_key(anode, "air.sample_mask_in")',
            'md_has_key(onode, "air.sample_mask")',
            'md_has_key(onode, "air.depth")',
            "nir_load_sample_mask_in",
            "FRAG_RESULT_SAMPLE_MASK",
            "FRAG_RESULT_DEPTH",
            "air.pack.unorm.rgb565",
            "AIR_INTR_PACK_UNORM_RGB565",
            "air.sample_texture_2d_grad",
            "AIR_INTR_SAMPLE_TEXTURE_2D_GRAD",
            "SAMPLE_COVERAGE_ENA",
            "ena |= (1u << 14);",
            "sh->ps_mrt_mask |= (1u << rt);",
            "sh->ps_spi_col_format |= 4u << (rt * 4u);",
            "multiple render targets beyond MRT7",
            "non-constant (function-constant) fragment render target index is not supported",
            "more than 32 fragment shader varying inputs",
            "more than 32 vertex shader varying outputs",
            "ps_input_cntl[m->varying_idx] = (m->varying_idx & 0x3Fu)",
            "air_align_pow2",
            "align = air_align_pow2(align);",
            "align = air_align_pow2(align)",
        ):
            self.assertIn(needle, fe, needle)
        self.assertIn("#define AIR_NIR_MAX_STAGE_OUTPUTS 32", ih)
        self.assertIn("uint32_t ps_input_cntl[32];", ih)
        self.assertIn("bool vs_has_vertex_inputs;", ih)
        for needle in (
            "lower_8bit_alu_cb",
            "PASS_BIT_SIZE",
            "if (sh->stage != AIR_NIR_STAGE_COMPUTE)",
            "sh->ps_color_mask",
            "ps_cb_shader_mask",
            "S_02880C_Z_EXPORT_ENABLE",
            "S_02880C_MASK_EXPORT_ENABLE",
            "i < sh->ps_num_interp && i < 32",
            "out_meta[o].varying_idx < 32",
        ):
            self.assertIn(needle, comp, needle)
        self.assertIn("NULLARC_AIR_NIR_SLOT_VERTEX_INPUT_TABLE", dylib)
        self.assertIn("NULLARC_AIR_NIR_SLOT_VERTEX_INPUT_TABLE 3u", abi)
        self.assertIn("#define NULLARC_AIR_NIR_GFX_MAX_PS_INPUT_CNTL   32u", abi)
        self.assertIn("spi_ps_input_cntl[NULLARC_AIR_NIR_GFX_MAX_PS_INPUT_CNTL]", abi)
        self.assertIn("uint32_t ps_input_cntl[32];", read(POC_ABI_H))

    def test_frontend_forbidden_kinds_and_graphics_patterns_fail_closed(self):
        fe = read(FRONTEND_C)
        for needle in (
            'md_has(anode, "texturecube_array")',
            'md_has(anode, "texture1d")',
            'md_has(anode, "array_ref")',
            'md_has(anode, "texture2d_ms")',
            'md_has(anode, "texture_buffer")',
            'md_has_key(anode, "air.imageblock")',
            "argument %ld is a non-2D AIR texture, which is not yet supported",
            "fragment render target 1 without render target 0 with discard is not supported",
            # Phase 17 lowered post-tessellation vertex shaders (air.patch) with explicit patch inputs; the
            # runtime loader still keeps air.patch fail-closed before dlopen.
            "AIR_ARG_PATCH_ID",
            "AIR_ARG_POSITION_IN_PATCH",
        ):
            self.assertIn(needle, fe, needle)
        self.assertNotIn('md_has(anode, "texture2d_array")', fe,
                         "texture2d_array metadata must now be modelled in the front end")
        self.assertIn('AIR_INTR_SAMPLE_TEXTURE_3D', fe, "Phase 13 models texture3d in frontend")
        self.assertIn('AIR_INTR_SAMPLE_TEXTURE_CUBE', fe, "Phase 13 models texturecube in frontend")
        self.assertIn('AIR texture3d/texturecube descriptors are not supported at runtime (fail closed)',
                      read(LOADER_C), "runtime loader must fail closed on texture3d/texturecube")

    def test_loader_conditional_2d_array_gate_and_slot_kind(self):
        lc = read(LOADER_C)
        lh = read(LOADER_H)
        self.assertIn('strstr(ll, "texture2d_array")', lc)
        self.assertIn("AIR texture2d_array descriptors are not supported at runtime (fail closed)", lc)
        self.assertIn("!allow_tex", lc)
        self.assertIn("NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY", lc)
        self.assertIn("#define NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY 2u", lh)

    def test_2d_array_srd_builder_and_runtime_optin_wiring_present(self):
        th = read(PM4_TEX_H)
        tc = read(PM4_TEX_C)
        ah = read(ASYNC_H)
        ac = read(ASYNC_C)
        nabi = read(NATIVE_ABI_H)
        drv = read(NATIVE_DRIVER_H)
        vkh = read(VK_H)
        vkc = read(VK_C)
        objs = read(OBJECTS_M)
        for needle in (
            "#define NVMTL_GFX11_SQ_RSRC_IMG_2D_ARRAY 13u",
            "#define NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS 8192u",
            "nvmtl_pm4_write_gfx11_tex2d_array_linear",
            "NVMTL_GFX11_T4_DEPTH",
            "NVMTL_GFX11_T4_BASE_ARRAY",
            "NVMTL_GFX11_T4_PITCH_MSB",
            "NVMTL_GFX11_T5_PERF_MOD_DEFAULT",
        ):
            self.assertIn(needle, th, needle)
        for needle in (
            "nvmtl_pm4_write_gfx11_tex2d_array_linear",
            "canonical_pitch",
            "NVMTL_GFX11_SQ_RSRC_IMG_2D_ARRAY",
            "NVMTL_GFX11_T4_BASE_ARRAY(0u)",
            "NVMTL_GFX11_T5_PERF_MOD(NVMTL_GFX11_T5_PERF_MOD_DEFAULT)",
        ):
            self.assertIn(needle, tc, needle)
        for needle in (
            "NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY 2u",
            "uint32_t                 tex_array_len;",
        ):
            self.assertIn(needle, ah, needle)
        for needle in (
            "async_air_tex_required_bytes",
            "NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY",
            "ts->tex_array_len == 0u || ts->tex_array_len > NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS",
            "nvmtl_gfx11_tex2d_array_linear_desc",
            "nvmtl_pm4_write_gfx11_tex2d_array_linear",
        ):
            self.assertIn(needle, ac, needle)
        for needle in (
            "set0_sampled_array_mask",
            "set0_storage_array_mask",
            "nvmtl_native_facts_from_spirv_ex",
            "allow_2d_array",
            "arrayed == 0u || (allow_2d_array && arrayed == 1u)",
        ):
            self.assertIn(needle, nabi, needle)
        self.assertIn("nvmtl_native_facts_from_spirv_ex(spv, bytes, 0, out)", nabi)
        self.assertRegex(drv, r"uint32_t\s+array_len;")
        for needle in ("native_set0_tex_array_mask", "native_set0_stex_array_mask"):
            self.assertIn(needle, vkh, needle)
        for needle in (
            "nvmtl_vk_native_air_2darray_allowed",
            "nvmtl_air_nir_textures_enabled()",
            "native_set0_tex_array_mask",
            "native_set0_stex_array_mask",
            "NVMTL_NATIVE_FALLBACK_TEXTURE",
            "nvmtl_vk_image_read_region_level_layer",
            "nvmtl_vk_image_write_region_level_layer",
            "mtl_type == 3",
            "NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS",
        ):
            self.assertIn(needle, vkc, needle)
        self.assertIn("array_2d", objs)
        self.assertIn("NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS", objs)

    def test_abi_and_label_invariants_preserved(self):
        fe = read(FRONTEND_C)
        abi = read(ABI_H)
        self.assertIn("#define MAX_LABELS 8192", fe)
        self.assertRegex(abi, r"#define\s+NULLARC_AIR_NIR_ABI_VERSION\s+1u")
        self.assertRegex(abi, r"#define\s+NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION\s+2u")
        self.assertRegex(read(PHX_TABLES_H),
                         r"static\s+constexpr\s+uint32_t\s+kKextBuild\s*=\s*36\s*;")

    def test_phase12_fixtures_exist_mit_and_well_formed(self):
        for name in PHASE12_FIXTURES:
            p = FIXTURES / name
            self.assertTrue(p.is_file(), f"missing fixture {p}")
            txt = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", txt, name)
            self.assertIn('target triple = "air64-apple-macosx15.0.0"', txt, name)

        vs = read(FIXTURES / "phase12_gfx_vs_vertex_input.ll")
        self.assertIn("!air.vertex = !{!0}", vs)
        self.assertIn('!"air.vertex_input"', vs)
        self.assertIn('!"air.location_index"', vs)
        self.assertIn('!"air.vertex_id"', vs)
        self.assertIn('!"air.position"', vs)
        self.assertIn('!"air.vertex_output"', vs)

        mrt3 = read(FIXTURES / "phase12_gfx_ps_mrt3.ll")
        self.assertIn("!air.fragment = !{!0}", mrt3)
        self.assertIn('!"air.render_target", i32 0,', mrt3)
        self.assertIn('!"air.render_target", i32 1,', mrt3)
        self.assertIn('!"air.render_target", i32 2,', mrt3)

        dm = read(FIXTURES / "phase12_gfx_ps_mrt_depth_mask.ll")
        self.assertIn("!air.fragment = !{!0}", dm)
        self.assertIn('!"air.depth"', dm)
        self.assertIn('!"air.sample_mask"', dm)
        self.assertIn('!"air.sample_mask_in"', dm)
        self.assertIn("define <{ <4 x float>, float, i32 }>", dm)

        many = read(FIXTURES / "phase12_gfx_ps_many_inputs.ll")
        self.assertIn("!air.fragment = !{!0}", many)
        self.assertGreaterEqual(many.count('!"air.fragment_input"'), 20)

        pack = read(FIXTURES / "phase12_gfx_ps_rgb565_pack.ll")
        self.assertIn("!air.fragment = !{!0}", pack)
        self.assertIn("@air.pack.unorm.rgb565.v3f16", pack)
        self.assertIn("<3 x half>", pack)

        grad = read(FIXTURES / "phase12_gfx_ps_grad.ll")
        self.assertIn("!air.fragment = !{!0}", grad)
        self.assertIn("air.sample_texture_2d_grad.v4f32", grad)
        self.assertIn("texture2d<float, access::sample>", grad)

        arr = read(FIXTURES / "phase12_tex2d_array_f32.ll")
        self.assertIn("!air.kernel = !{!0}", arr)
        self.assertIn("air.sample_texture_2d_array", arr)
        self.assertIn("air.write_texture_2d_array", arr)
        self.assertIn("air.get_array_size_texture_2d_array", arr)
        self.assertIn("texture2d_array<float, access::sample>", arr)
        self.assertIn("texture2d_array<float, access::write>", arr)

    def test_asan_ubsan_c_unit_suites_pass(self):
        r = subprocess.run([str(ensure_loader_bin())], capture_output=True, text=True,
                           cwd=str(ROOT), env=clean_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("PASS", r.stdout)
        self.assertIn("texture2d_array", read(LOADER_TEST_C))

        r2 = subprocess.run([str(ensure_native_bin())], capture_output=True, text=True,
                            cwd=str(ROOT), env=clean_env())
        self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
        self.assertIn("OK", r2.stdout)
        self.assertIn("test_async_runtime_air_textures_2d_array_direct", read(NATIVE_TEST_C))
        self.assertIn("test_p12_gfx11_tex2d_array_descriptor_encoding_and_refusals", read(NATIVE_TEST_C))

    def test_makefile_phase12_targets_and_dry_run_skip(self):
        mk = read(MAKEFILE)
        self.assertIn("check-stage3-air-nir-phase12:", mk)
        self.assertIn("test-stage3-phase12:", mk)
        self.assertIn("stage3-air-nir-phase12-dry-run:", mk)
        self.assertIn("tests/test_stage3_phase12_gfx_tex2darray.py", mk)
        start = mk.index("stage3-air-nir-phase12-dry-run:")
        block = mk[start:start + 900]
        self.assertIn("skipping", block)
        self.assertNotIn("--live", block)
        r = subprocess.run(["make", "stage3-air-nir-phase12-dry-run", "MESA_DIR=", "MESA_BUILD="],
                           capture_output=True, text=True, cwd=str(ROOT))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("skipping", r.stdout + r.stderr)

    def test_phase12_doc_and_raw_privacy_audit(self):
        audit = ROOT / ".github" / "scripts" / "privacy_audit.py"
        targets = [FIXTURES / n for n in PHASE12_FIXTURES]
        if DOC.is_file():
            targets.append(DOC)
            doc = read(DOC)
            for needle in ("Phase 12", "texture2d_array", "68/113", "16/36", "52/77",
                           "Release", "Debug", "MAX_LABELS 8192", "6 exported symbols",
                           "strictly offline", "tessellation", "imageblock",
                           "NVMTL_AIR_COMPILER_TEX=1", "SQ_RSRC_IMG_2D_ARRAY", "8192"):
                self.assertIn(needle, doc, needle)
        else:
            self.fail(f"missing Phase 12 doc {DOC}")
        forbidden = [
            re.compile("/" + "Users/"),
            re.compile("Library/Caches/" + "nvmtl"),
            re.compile("postfix" + "Primary|prefix" + "Primary"),
            re.compile("MPS" + "ComplexF32"),
            re.compile("air" + "cache"),
        ]
        for p in targets:
            txt = read(p)
            for pat in forbidden:
                self.assertIsNone(pat.search(txt), f"privacy violation {pat.pattern!r} in {p}")
        self.assertTrue(audit.is_file(), "privacy_audit.py missing")


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set")
class Phase12MesaIntegrationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        env = os.environ.copy()
        subprocess.run(["sh", str(DYLIB_BUILD), str(DYLIB)], check=True, cwd=str(ROOT), env=env)
        subprocess.run(["sh", str(BUILD_SH)], check=True, cwd=str(ROOT), env=env)

    def test_dylib_exports_exact_six_symbols_and_three_system_libs(self):
        r = subprocess.run(["nm", "-gU", str(DYLIB)], capture_output=True, text=True, check=True)
        syms = {line.split()[-1] for line in r.stdout.splitlines() if line.strip()}
        self.assertEqual(syms, EXPECTED_SYMBOLS, r.stdout)

        r2 = subprocess.run(["otool", "-L", str(DYLIB)], capture_output=True, text=True, check=True)
        deps = set()
        for line in r2.stdout.splitlines()[1:]:
            tok = line.strip().split()[0]
            if tok and not tok.startswith("@rpath/"):
                deps.add(Path(tok).name)
        self.assertEqual(deps, ALLOWED_DEPS, r2.stdout)

    def _gfx_env(self):
        return {
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_COMPILER": "nir",
            "NVMTL_AIR_GRAPHICS_COMPILER": "nir",
            "NVMTL_AIR_NIR_DYLIB": str(DYLIB),
        }

    def test_phase12_graphics_fixtures_loader_phase1_parity_and_metadata(self):
        cases = [
            ("phase12_gfx_vs_vertex_input.ll", "vertex", False, {
                "abi_version": "2", "stage": "2", "reason": "0", "reason_name": "ok",
                "user_sgprs": "6", "n_slots": "1", "num_inputs": "2", "num_outputs": "2",
                "vs_params": "1", "vs_attr_ring": "1",
            }),
            ("phase12_gfx_ps_mrt3.ll", "fragment", False, {
                "stage": "3", "reason_name": "ok", "num_outputs": "3",
                "col_fmt": "0x00000444", "cb_mask": "0x00000FFF",
                "ps_in_ena": "0x00000002", "db_ctrl": "0x00000010",
            }),
            ("phase12_gfx_ps_mrt_depth_mask.ll", "fragment", False, {
                "stage": "3", "reason_name": "ok", "num_outputs": "3",
                "col_fmt": "0x00000004", "cb_mask": "0x0000000F",
                "ps_in_ena": "0x00004002", "ps_in_addr": "0x00004002",
                "db_ctrl": "0x00000111",
            }),
            ("phase12_gfx_ps_many_inputs.ll", "fragment", False, {
                "stage": "3", "reason_name": "ok", "num_inputs": "20", "num_outputs": "1",
                "ps_cntl_count": "20", "ps_cntl0": "0x00000000",
                "col_fmt": "0x00000004", "cb_mask": "0x0000000F",
            }),
            ("phase12_gfx_ps_rgb565_pack.ll", "fragment", False, {
                "stage": "3", "reason_name": "ok", "num_outputs": "1",
                "col_fmt": "0x00000004", "cb_mask": "0x0000000F",
            }),
            ("phase12_gfx_ps_grad.ll", "fragment", True, {
                "stage": "3", "reason_name": "ok", "num_outputs": "1",
                "has_textures": "1", "n_textures": "1", "n_samplers": "1",
                "user_sgprs": "2", "desc_sgpr": "0x0",
            }),
        ]
        for fixture, stage, allow_tex, expected in cases:
            with self.subTest(fixture=fixture):
                fxp = FIXTURES / fixture
                largs = ["--compile-graphics", str(fxp), stage, "--dump-isa"]
                if allow_tex:
                    largs.append("--allow-textures")
                r = run_loader(largs, self._gfx_env())
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                st, tel, loader_isa = parse_gfx_output(r.stdout)
                self.assertEqual(st["rc"], "0", st)
                self.assertEqual(tel["graphics_attempts"], "1", tel)
                self.assertEqual(tel["graphics_hits"], "1", tel)
                self.assertEqual(tel["graphics_unsupported_fallbacks"], "0", tel)
                self.assertEqual(tel["graphics_compile_failures"], "0", tel)
                self.assertEqual(tel["dlopen_ok"], "1", tel)
                for k, v in expected.items():
                    self.assertEqual(st[k], v, f"{k} mismatch on {fixture}: got {st[k]} expected {v}")
                if stage == "fragment" and "ps_in_ctrl" in st:
                    # SPI_PS_IN_CONTROL.NUM_INTERP occupies bits [5:0].
                    self.assertEqual(int(st["ps_in_ctrl"], 16) & 0x3F,
                                     int(st["ps_cntl_count"]) & 0x3F, st)

                p1_isa, _ = run_phase1_isa(fxp, (16, 16, 1), allow_textures=allow_tex, stage=stage)
                self.assertEqual(loader_isa, p1_isa, f"ISA mismatch on {fixture}")
                self.assertEqual(loader_isa[-1], 0xBFB00000, f"{fixture} missing s_endpgm")

    def test_phase12_graphics_fail_closed_cases(self):
        # Textured PS without --allow-textures stays fail-closed.
        r = run_loader(["--compile-graphics", str(FIXTURES / "phase12_gfx_ps_grad.ll"), "fragment"],
                       self._gfx_env())
        self.assertNotEqual(r.returncode, 0)
        st, tel, _ = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "-6", st)
        self.assertEqual(st["reason_name"], "unsupported_feature", st)
        self.assertEqual(tel["graphics_unsupported_fallbacks"], "1", tel)
        self.assertEqual(tel["graphics_compile_failures"], "0", tel)

        # MRT1-only fragment shader with discard stays fail-closed.
        base = read(FIXTURES / "gfx_ps_rounded_rect_mask.ll")
        mrt1 = base.replace('!{!"air.render_target", i32 0, i32 0,',
                            '!{!"air.render_target", i32 1, i32 0,')
        self.assertNotEqual(mrt1, base)
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "mrt1_discard.ll"
            p.write_text(mrt1, encoding="utf-8")
            r = run_loader(["--compile-graphics", str(p), "fragment"], self._gfx_env())
            self.assertNotEqual(r.returncode, 0)
            st, tel, _ = parse_gfx_output(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "-6", st)
            self.assertEqual(st["reason_name"], "unsupported_feature", st)
            self.assertIn("render target 1 without render target 0 with discard", st.get("diag", ""), st)
            self.assertEqual(tel["graphics_unsupported_fallbacks"], "1", tel)
            self.assertEqual(tel["graphics_compile_failures"], "0", tel)

    def test_phase12_array_compute_fixture_opt_in_gate_and_isa_parity(self):
        fx = FIXTURES / "phase12_tex2d_array_f32.ll"
        r = subprocess.run([str(PHASE1_BIN), f"--fixture={fx}", "--allow-textures"],
                           capture_output=True, text=True, cwd=str(ROOT))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("PASS", r.stdout)
        self.assertNotIn("FAIL", r.stdout)
        isa, _ = run_phase1_isa(fx, (16, 16, 1), allow_textures=True)
        self.assertEqual(isa[-1], 0xBFB00000, "array fixture missing s_endpgm")
        self.assertTrue(any((w & 0xFFFF0000) == 0xF07C0000 for w in isa), "array fixture missing MIMG image_sample")
        self.assertTrue(any((w & 0xFFFF0000) == 0xF0180000 for w in isa), "array fixture missing MIMG image_store")

        base_env = {
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_COMPILER": "nir",
            "NVMTL_AIR_NIR_DYLIB": str(DYLIB),
        }
        for tex_val in (None, "0"):
            env = dict(base_env)
            if tex_val is not None:
                env["NVMTL_AIR_COMPILER_TEX"] = tex_val
            r = run_loader(["--compile", str(fx), "16", "16", "1", "--tex-flag"], env)
            self.assertNotEqual(r.returncode, 0, f"array fixture must fail closed when TEX={tex_val}")
            st, tel, _ = parse_compute_output(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "-6", f"TEX={tex_val}: {st}")
            self.assertEqual(tel["unsupported_fallbacks"], "1", f"TEX={tex_val}: {tel}")
            self.assertEqual(tel["compile_failures"], "0", f"TEX={tex_val}: {tel}")
            self.assertEqual(tel["dlopen_ok"], "0", f"TEX={tex_val} must not dlopen")

        env = dict(base_env)
        env["NVMTL_AIR_COMPILER_TEX"] = "1"
        r = run_loader(["--compile", str(fx), "16", "16", "1", "--tex-flag", "--dump-isa"], env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, loaded_isa = parse_compute_output(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(st["layout_valid"], "1", st)
        self.assertEqual(st["layout_ok"], "1", st)
        self.assertEqual(st["ib_checks_ok"], "1", st)
        self.assertEqual(st["has_textures"], "1", st)
        self.assertEqual(st["n_textures"], "2", st)
        self.assertEqual(st["n_samplers"], "1", st)
        self.assertEqual(st["user_sgpr"], "2", st)
        self.assertEqual(st["desc_sgpr"], "0x0", st)
        self.assertEqual(st["desc_bytes"], "96", st)
        self.assertEqual(tel["hits"], "1", tel)
        self.assertEqual(tel["dlopen_ok"], "1", tel)
        self.assertEqual(tel["compile_failures"], "0", tel)
        self.assertEqual(tel["unsupported_fallbacks"], "0", tel)
        self.assertEqual(loaded_isa, isa, "array fixture ISA mismatch between loader and air_nir_phase1")

    def test_phase12_forbidden_texture_kinds_fail_closed_even_with_tex_optin(self):
        base = read(FIXTURES / "phase12_tex2d_array_f32.ll")
        env = {
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_COMPILER": "nir",
            "NVMTL_AIR_COMPILER_TEX": "1",
            "NVMTL_AIR_NIR_DYLIB": str(DYLIB),
        }
        with tempfile.TemporaryDirectory() as td:
            for kind in ("texture3d", "texturecube", "texture1d", "texture2d_ms", "texture_buffer"):
                with self.subTest(kind=kind):
                    src = base.replace("texture2d_array", kind)
                    self.assertNotEqual(src, base)
                    p = Path(td) / f"{kind}.ll"
                    p.write_text(src, encoding="utf-8")
                    r = run_loader(["--compile", str(p), "16", "16", "1", "--tex-flag"], env)
                    self.assertNotEqual(r.returncode, 0, f"{kind} must fail closed")
                    st, tel, _ = parse_compute_output(r.stdout + r.stderr)
                    self.assertEqual(st["rc"], "-6", f"{kind}: {st}")
                    if kind in ("texture3d", "texturecube"):
                        # Phase 13: runtime loader rejects texture3d/texturecube fail-closed before dlopen.
                        self.assertIn("texture3d/texturecube descriptors are not supported at runtime",
                                      st.get("diag", ""), st)
                        self.assertEqual(tel["dlopen_ok"], "0", f"{kind}: {tel}")
                    else:
                        self.assertIn("non-2D AIR texture", st.get("diag", ""), st)
                        self.assertEqual(tel["dlopen_ok"], "1", f"{kind}: {tel}")
                    self.assertEqual(tel["unsupported_fallbacks"], "1", f"{kind}: {tel}")
                    self.assertEqual(tel["compile_failures"], "0", f"{kind}: {tel}")


if __name__ == "__main__":
    unittest.main(verbosity=2)
