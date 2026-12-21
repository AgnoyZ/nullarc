#!/usr/bin/env python3
"""Gate Stage 3 Phase 13: texture3d/texturecube frontend lowering, residual graphics fixes & fail-closed guards.

Always-on (no-Mesa) tests verify:
  * air_nir_frontend.c models texture3d/texturecube metadata and lowers air.read/write/sample_texture_3d,
    air.sample_texture_3d_grad, air.sample/gather_texture_cube, air.sample_texture_cube_grad,
    air.sample_compare_depth_2d, 3D/cube resinfo and air.get_array_size_texture_2d_array, plus the
    residual intrinsics (fast_sincos/sincos, reverse_bits, llvm.bswap, rgb10a2 pack/unpack) and names
    array_ref<texture2d[_array]<...>> as AIR_ARG_TEXTURE_ARRAY_REF (64-bit buffer BDA);
  * air_nir_compiler.c lowers cube coordinates with ac_nir_lower_tex_coords only when sh->has_cube and
    runs the narrow compute-only lower_8bit_noncompare_cb (PASS_BIT_SIZE + late PASS_PACK) so 8-bit
    minmax/shift ops are selectable while 8-bit compares/phis stay untouched (avoids ACO lower_branches
    crash on scratch-backed compute loops);
  * non-2D texture kinds (texturecube_array, depthcube, texture1d, texture2d_ms, texture_buffer,
    non-2D array_ref), imageblock and tessellation (air.patch) stay fail-closed in the front end;
  * nvmtl_air_nir_loader.c rejects texture3d/texturecube and array_ref<texture... descriptors fail-closed
    before dlopen in both compute and graphics paths, while array_ref<void> is not over-blocked;
  * ABI/label/build invariants hold (MAX_LABELS 8192, 6 exported symbols, kKextBuild 36, ABI v1/v2);
  * Phase 13 hand-written MIT synthetic fixtures exist, carry SPDX-License-Identifier: MIT, and are
    well formed (texture3d sample/write/resinfo compute, texturecube compute, texture3d/cube PS,
    depth2d compare PS);
  * Makefile Phase 13 targets exist, the phase13 dry-run skips cleanly without Mesa, and the new test
    is wired into the default test target;
  * ASan/UBSan C unit suites (test_air_nir_loader, test_native_compute_backend) pass;
  * Strict RAW-text privacy audit across Phase 13 files (zero proprietary markers, user paths, or
    cache paths) and the Phase 13 doc carries the required coverage and fail-closed notes.

When MESA_DIR and MESA_BUILD are set, builds libnullarc_air_nir.dylib + air_nir_phase1 and verifies:
  * nm -gU exports ONLY the exact 6 ABI symbols (3 compute v1 + 3 graphics v2);
  * otool -L links ONLY the exact 3 system libraries (/usr/lib/{libc++.1,libSystem.B,libz.1}.dylib);
  * texture3d/texturecube compute fixtures compile cleanly via the direct dylib entry point with
    exact phase1 ISA parity and expected NIR markers (3D / image_dim=3D, cube_amd / Cube), while the
    runtime compute loader refuses them fail-closed before dlopen even with NVMTL_AIR_COMPILER_TEX=1;
  * graphics texture3d/texturecube/depth2d-compare fixtures compile via the direct dylib and phase1
    with exact ISA parity; depth2d compare also compiles through the graphics loader with exact ISA
    parity and expected metadata, while texture3d/texturecube graphics fail closed before dlopen;
  * array_ref<texture...> probe modules fail closed before dlopen through both runtime loaders, while
    an array_ref<void> probe reaches dlopen (not over-blocked).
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
LOADER_H = ROOT / "src/nmplugin/nvmtl_air_nir_loader.h"
LOADER_C = ROOT / "src/nmplugin/nvmtl_air_nir_loader.c"
PM4_C = ROOT / "src/nmplugin/nvmtl_pm4_compute.c"
PM4_TEX_C = ROOT / "src/nmplugin/nvmtl_pm4_gfx11_tex.c"
PM4_TEX_H = ROOT / "src/nmplugin/nvmtl_pm4_gfx11_tex.h"
NATIVE_C = ROOT / "src/nmplugin/nvmtl_native_compute.c"
RADV_BINARY_C = ROOT / "src/nmplugin/nvmtl_radv_binary.c"
NATIVE_RUNTIME_C = ROOT / "src/nmplugin/nvmtl_native_runtime.c"
ASYNC_H = ROOT / "src/nmplugin/nvmtl_native_async.h"
ASYNC_C = ROOT / "src/nmplugin/nvmtl_native_async.c"
NATIVE_ABI_H = ROOT / "src/nmplugin/nvmtl_native_abi.h"
NATIVE_DRIVER_H = ROOT / "src/nmplugin/nvmtl_native_driver.h"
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
DOC = ROOT / "docs/STAGE3-AIR-NIR-PHASE13-TEX3D-CUBE.md"
MAKEFILE = ROOT / "Makefile"

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")

PHASE13_FIXTURES = [
    "phase13_tex3d_f32.ll",
    "phase13_texcube_f32.ll",
    "phase13_gfx_ps_tex3d.ll",
    "phase13_gfx_ps_cube.ll",
    "phase13_depth2d_compare.ll",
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


def parse_direct_output(text: str):
    status = isa = None
    for line in text.splitlines():
        if line.startswith("DIRECT_STATUS "):
            status = parse_kv(line[len("DIRECT_STATUS "):])
        elif line.startswith("DIRECT_ISA "):
            isa = [int(x, 16) for x in line[len("DIRECT_ISA "):].split()]
    return status, isa


def phase1_cmd(fixture: Path, tg, allow_textures: bool, stage: str = "", dump_isa: bool = True):
    cmd = [str(PHASE1_BIN)]
    if dump_isa:
        cmd.append("--dump-isa")
    cmd.append(f"--fixture={fixture}")
    if stage:
        cmd.append(f"--stage={stage}")
        cmd.append("--allow-graphics")
    else:
        cmd.append(f"--tg={tg[0]},{tg[1]},{tg[2]}")
    if allow_textures:
        cmd.append("--allow-textures")
    return cmd


def run_phase1_isa(fixture: Path, tg, allow_textures: bool, stage: str = ""):
    r = subprocess.run(phase1_cmd(fixture, tg, allow_textures, stage), capture_output=True,
                       text=True, cwd=str(ROOT))
    if r.returncode != 0:
        raise AssertionError(f"air_nir_phase1 failed on {fixture.name}: {r.stdout}\n{r.stderr}")
    isa_part = r.stdout.split("---- ISA")[1]
    if "G4 " in isa_part:
        isa_part = isa_part.split("G4 ")[0]
    words = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{8})", isa_part)]
    return words, r.stdout


def run_phase1_nir(fixture: Path, allow_textures: bool, stage: str = ""):
    env = clean_env({"AIR_NIR_DUMP_NIR": "1"})
    cmd = phase1_cmd(fixture, (16, 16, 1), allow_textures, stage, dump_isa=False)
    r = subprocess.run(cmd, capture_output=True, text=True, cwd=str(ROOT), env=env)
    if r.returncode != 0:
        raise AssertionError(f"air_nir_phase1 (NIR dump) failed on {fixture.name}: {r.stdout}\n{r.stderr}")
    return r.stdout


class Phase13ContractTests(unittest.TestCase):
    def test_frontend_and_compiler_phase13_lowerings_present(self):
        fe = read(FRONTEND_C)
        comp = read(COMPILER_C)
        ih = read(INTERNAL_H)
        dylib = read(DYLIB_C)
        for needle in (
            "AIR_ARG_TEXTURE_ARRAY_REF",
            "AIR_INTR_READ_TEXTURE_3D",
            "AIR_INTR_WRITE_TEXTURE_3D",
            "AIR_INTR_SAMPLE_TEXTURE_3D",
            "AIR_INTR_SAMPLE_TEXTURE_3D_GRAD",
            "AIR_INTR_GET_WIDTH_TEXTURE_3D",
            "AIR_INTR_GET_HEIGHT_TEXTURE_3D",
            "AIR_INTR_GET_DEPTH_TEXTURE_3D",
            "AIR_INTR_SAMPLE_TEXTURE_CUBE",
            "AIR_INTR_SAMPLE_TEXTURE_CUBE_GRAD",
            "AIR_INTR_GATHER_TEXTURE_CUBE",
            "AIR_INTR_SAMPLE_COMPARE_DEPTH_2D",
            "AIR_INTR_GET_ARRAY_SIZE_TEXTURE_2D_ARRAY",
            "AIR_INTR_PACK_UNORM_RGB10A2",
            "AIR_INTR_UNPACK_UNORM_RGB10A2",
            '{"air.read_texture_3d",',
            '{"air.write_texture_3d",',
            '{"air.sample_texture_3d",',
            '{"air.sample_texture_3d_grad",',
            '{"air.sample_texture_cube",',
            '{"air.sample_texture_cube_grad",',
            '{"air.gather_texture_cube",',
            '{"air.sample_compare_depth_2d",',
            '{"air.get_array_size_texture_2d_array",',
            '{"air.pack.unorm.rgb10a2",',
            '{"air.unpack.unorm.rgb10a2",',
            '{"air.get_depth_texture_3d",',
            '{"air.get_width_texture_cube",',
            '{"air.get_height_texture_cube",',
            "nir_bindless_image_load",
            "nir_bindless_image_store",
            "GLSL_SAMPLER_DIM_3D",
            "GLSL_SAMPLER_DIM_CUBE",
            "f->sh->has_cube = true;",
            'md_has(anode, "array_ref<texture2d<")',
            'md_has(anode, "array_ref<texture2d_array<")',
            'md_has(anode, "array_ref")',
            'strcmp(op, "fast_sincos") == 0',
            'strcmp(op, "sincos") == 0',
            'strcmp(op, "reverse_bits") == 0',
            'strncmp(name, "llvm.bswap.", 11) == 0',
            "cases[256]",
            "test_block[256]",
        ):
            self.assertIn(needle, fe, needle)
        self.assertIn("bool has_cube;", ih)
        self.assertIn("AIR_ARG_TEXTURE_ARRAY_REF", ih)
        self.assertIn("#define AIR_NIR_MAX_STAGE_OUTPUTS 32", ih)
        for needle in (
            "sh->has_cube",
            "ac_nir_lower_tex_coords",
            ".gfx_level = GFX11",
            "lower_8bit_noncompare_cb",
            "lower_8bit_alu_cb",
            "PASS_BIT_SIZE",
            "PASS_PACK",
            "if (sh->stage != AIR_NIR_STAGE_COMPUTE)",
            "nir_lower_bit_size(nir, lower_8bit_noncompare_cb, NULL)",
            "nir_lower_bit_size(nir, lower_8bit_alu_cb, NULL)",
            "if (sh->stage == AIR_NIR_STAGE_COMPUTE)",
        ):
            self.assertIn(needle, comp, needle)
        self.assertIn("AIR_ARG_TEXTURE_ARRAY_REF", dylib)

    def test_frontend_forbidden_kinds_and_runtime_loader_guards(self):
        fe = read(FRONTEND_C)
        for needle in (
            'md_has(anode, "texturecube_array")',
            'md_has(anode, "depthcube")',
            'md_has(anode, "texture1d")',
            'md_has(anode, "texture2d_ms")',
            'md_has(anode, "texture_buffer")',
            'md_has_key(anode, "air.imageblock")',
            "is_array_ref && !(array_ref_ok2d || array_ref_ok2da)",
            "argument %ld is a non-2D AIR texture, which is not yet supported",
            "fragment render target 1 without render target 0 with discard is not supported",
            # Phase 17 lowered post-tessellation vertex shaders (air.patch) with explicit patch inputs; the
            # runtime loader still keeps air.patch fail-closed before dlopen.
            "AIR_ARG_PATCH_ID",
            "AIR_ARG_POSITION_IN_PATCH",
            "#define AIR_LABEL_MAX 512",
        ):
            self.assertIn(needle, fe, needle)
        lc = read(LOADER_C)
        for needle in (
            "air_ll_mentions_3d_or_cube_texture",
            "air_ll_mentions_array_ref_texture",
            'strstr(ll, "texture3d")',
            'strstr(ll, "texturecube")',
            'strstr(ll, "array_ref<texture")',
            "AIR texture3d/texturecube descriptors are not supported at runtime (fail closed)",
            "AIR array_ref texture descriptors are not supported at runtime (fail closed)",
            "AIR texture3d/texturecube graphics descriptors are not supported at runtime (fail closed)",
            "AIR array_ref graphics texture descriptors are not supported at runtime (fail closed)",
        ):
            self.assertIn(needle, lc, needle)

    def test_abi_and_label_invariants_preserved(self):
        fe = read(FRONTEND_C)
        abi = read(ABI_H)
        self.assertIn("#define MAX_LABELS 8192", fe)
        self.assertIn("#define AIR_LABEL_MAX 512", fe)
        self.assertRegex(abi, r"#define\s+NULLARC_AIR_NIR_ABI_VERSION\s+1u")
        self.assertRegex(abi, r"#define\s+NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION\s+2u")
        self.assertIn("spi_ps_input_cntl[NULLARC_AIR_NIR_GFX_MAX_PS_INPUT_CNTL]", abi)
        self.assertRegex(read(PHX_TABLES_H),
                         r"static\s+constexpr\s+uint32_t\s+kKextBuild\s*=\s*36\s*;")

    def test_phase13_fixtures_exist_mit_and_well_formed(self):
        for name in PHASE13_FIXTURES:
            p = FIXTURES / name
            self.assertTrue(p.is_file(), f"missing fixture {p}")
            txt = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", txt, name)
            self.assertIn('target triple = "air64-apple-macosx15.0.0"', txt, name)

        tex3d = read(FIXTURES / "phase13_tex3d_f32.ll")
        self.assertIn("!air.kernel = !{!0}", tex3d)
        self.assertIn("air.sample_texture_3d.v4f32", tex3d)
        self.assertIn("air.write_texture_3d.v4f32", tex3d)
        self.assertIn("air.get_width_texture_3d", tex3d)
        self.assertIn("air.get_height_texture_3d", tex3d)
        self.assertIn("air.get_depth_texture_3d", tex3d)
        self.assertIn("air.get_num_mip_levels_texture_3d", tex3d)
        self.assertIn("texture3d<float, access::sample>", tex3d)
        self.assertIn("texture3d<float, access::write>", tex3d)

        cube = read(FIXTURES / "phase13_texcube_f32.ll")
        self.assertIn("!air.kernel = !{!0}", cube)
        self.assertIn("air.sample_texture_cube.v4f32", cube)
        self.assertIn("air.get_width_texture_cube", cube)
        self.assertIn("air.get_height_texture_cube", cube)
        self.assertIn("air.get_num_mip_levels_texture_cube", cube)
        self.assertIn("texturecube<float, access::sample>", cube)

        ps3d = read(FIXTURES / "phase13_gfx_ps_tex3d.ll")
        self.assertIn("!air.fragment = !{!0}", ps3d)
        self.assertIn("air.sample_texture_3d.v4f32", ps3d)
        self.assertIn("texture3d<float, access::sample>", ps3d)
        self.assertIn('!"air.render_target", i32 0,', ps3d)

        pscube = read(FIXTURES / "phase13_gfx_ps_cube.ll")
        self.assertIn("!air.fragment = !{!0}", pscube)
        self.assertIn("air.sample_texture_cube.v4f32", pscube)
        self.assertIn("texturecube<float, access::sample>", pscube)
        self.assertIn('!"air.render_target", i32 0,', pscube)

        depth = read(FIXTURES / "phase13_depth2d_compare.ll")
        self.assertIn("!air.fragment = !{!0}", depth)
        self.assertIn("air.sample_compare_depth_2d.f32", depth)
        self.assertIn("depth2d<float, access::sample>", depth)
        self.assertIn('!"air.render_target", i32 0,', depth)

    def test_asan_ubsan_c_unit_suites_pass(self):
        r = subprocess.run([str(ensure_loader_bin())], capture_output=True, text=True,
                           cwd=str(ROOT), env=clean_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("PASS", r.stdout)
        self.assertIn("no dlopen on default path", r.stdout)
        ltc = read(LOADER_TEST_C)
        for needle in (
            "test_texture3d_cube_and_array_ref_gate_before_dlopen",
            "test_graphics_texture3d_cube_and_array_ref_gate_before_dlopen",
            "direct_dylib_main",
            "--direct-dylib",
        ):
            self.assertIn(needle, ltc, needle)

        r2 = subprocess.run([str(ensure_native_bin())], capture_output=True, text=True,
                            cwd=str(ROOT), env=clean_env())
        self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
        self.assertIn("OK", r2.stdout)
        ntc = read(NATIVE_TEST_C)
        self.assertIn("test_async_runtime_air_textures_2d_array_direct", ntc)
        self.assertIn("test_p12_gfx11_tex2d_array_descriptor_encoding_and_refusals", ntc)

    def test_makefile_phase13_targets_and_dry_run_skip(self):
        mk = read(MAKEFILE)
        self.assertIn("check-stage3-air-nir-phase13:", mk)
        self.assertIn("test-stage3-phase13:", mk)
        self.assertIn("stage3-air-nir-phase13-dry-run:", mk)
        self.assertIn("tests/test_stage3_phase13_tex3d_cube.py", mk)
        start = mk.index("stage3-air-nir-phase13-dry-run:")
        block = mk[start:start + 1000]
        self.assertIn("skipping", block)
        self.assertNotIn("--live", block)
        r = subprocess.run(["make", "stage3-air-nir-phase13-dry-run", "MESA_DIR=", "MESA_BUILD="],
                           capture_output=True, text=True, cwd=str(ROOT))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("skipping", r.stdout + r.stderr)

    def test_phase13_doc_and_raw_privacy_audit(self):
        audit = ROOT / ".github" / "scripts" / "privacy_audit.py"
        targets = [FIXTURES / n for n in PHASE13_FIXTURES]
        if DOC.is_file():
            targets.append(DOC)
            doc = read(DOC)
            for needle in ("Phase 13", "texture3d", "texturecube", "array_ref",
                           "88/113", "72/77", "16/36", "85/113", "699/744", "696/744",
                           "895/900", "874/900",
                           "Release", "Debug", "MAX_LABELS 8192", "6 exported symbols",
                           "strictly offline", "tessellation", "imageblock",
                           "NVMTL_AIR_COMPILER_TEX=1", "fail-closed"):
                self.assertIn(needle, doc, needle)
        else:
            self.fail(f"missing Phase 13 doc {DOC}")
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
class Phase13MesaIntegrationTests(unittest.TestCase):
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

    def _direct_env(self):
        return {"NVMTL_AIR_NIR_DYLIB": str(DYLIB)}

    def _compute_loader_env(self):
        return {
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_COMPILER": "nir",
            "NVMTL_AIR_COMPILER_TEX": "1",
            "NVMTL_AIR_NIR_DYLIB": str(DYLIB),
        }

    def _gfx_env(self):
        return {
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_GRAPHICS_COMPILER": "nir",
            "NVMTL_AIR_NIR_DYLIB": str(DYLIB),
        }

    def test_phase13_compute_fixtures_direct_dylib_parity_nir_and_loader_gate(self):
        cases = [
            ("phase13_tex3d_f32.ll", {
                "rc": "0", "instructions": "98", "vgprs": "16", "sgprs": "108",
                "user_sgpr": "2", "scratch": "1024", "diag": "none",
            }, 0xF0180000, ("3D", "image_dim=3D")),
            ("phase13_texcube_f32.ll", {
                "rc": "0", "instructions": "93", "vgprs": "16", "sgprs": "108",
                "user_sgpr": "4", "scratch": "1024", "diag": "none",
            }, None, ("cube_amd", "Cube")),
        ]
        for fixture, expected, store_mask, nir_marks in cases:
            with self.subTest(fixture=fixture):
                fx = FIXTURES / fixture
                r = run_loader(["--direct-dylib", str(fx), "compute", "--allow-textures", "--dump-isa"],
                               self._direct_env())
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                st, direct_isa = parse_direct_output(r.stdout)
                self.assertIsNotNone(st, r.stdout)
                for k, v in expected.items():
                    self.assertEqual(st.get(k), v, f"{k} mismatch on {fixture}: {st}")
                self.assertTrue(direct_isa, f"missing direct ISA on {fixture}")
                self.assertEqual(direct_isa[-1], 0xBFB00000, f"{fixture} missing s_endpgm")
                self.assertTrue(any((w & 0xFFFF0000) == 0xF07C0000 for w in direct_isa),
                                f"{fixture} missing MIMG image_sample")
                if store_mask is not None:
                    self.assertTrue(any((w & 0xFFFF0000) == store_mask for w in direct_isa),
                                    f"{fixture} missing MIMG image_store")

                p1_isa, _ = run_phase1_isa(fx, (16, 16, 1), allow_textures=True)
                self.assertEqual(direct_isa, p1_isa, f"ISA mismatch on {fixture}")

                nir = run_phase1_nir(fx, allow_textures=True)
                for mark in nir_marks:
                    self.assertIn(mark, nir, f"{fixture} NIR missing {mark!r}")

                r = run_loader(["--compile", str(fx), "16", "16", "1", "--tex-flag"],
                               self._compute_loader_env())
                self.assertNotEqual(r.returncode, 0, f"{fixture} must fail closed at runtime")
                st2, tel, _ = parse_compute_output(r.stdout + r.stderr)
                self.assertEqual(st2["rc"], "-6", st2)
                self.assertIn("texture3d/texturecube descriptors are not supported at runtime",
                              st2.get("diag", ""), st2)
                self.assertEqual(tel["dlopen_ok"], "0", tel)
                self.assertEqual(tel["unsupported_fallbacks"], "1", tel)
                self.assertEqual(tel["compile_failures"], "0", tel)
                self.assertEqual(tel["attempts"], "1", tel)
                self.assertEqual(tel["hits"], "0", tel)

    def test_phase13_graphics_fixtures_direct_dylib_parity_nir_and_loader(self):
        cases = [
            ("phase13_gfx_ps_tex3d.ll", {
                "rc": "0", "reason": "0", "instructions": "60", "vgprs": "16", "sgprs": "108",
                "has_textures": "1", "n_textures": "1", "n_samplers": "1",
                "num_inputs": "1", "num_outputs": "1", "diag": "none",
            }, ("3D",)),
            ("phase13_gfx_ps_cube.ll", {
                "rc": "0", "reason": "0", "instructions": "76", "vgprs": "16", "sgprs": "108",
                "has_textures": "1", "n_textures": "1", "n_samplers": "1",
                "num_inputs": "1", "num_outputs": "1", "diag": "none",
            }, ("cube_amd", "Cube")),
            ("phase13_depth2d_compare.ll", {
                "rc": "0", "reason": "0", "instructions": "43", "vgprs": "16", "sgprs": "108",
                "has_textures": "1", "n_textures": "1", "n_samplers": "1",
                "num_inputs": "1", "num_outputs": "1", "diag": "none",
            }, ("comparator",)),
        ]
        for fixture, expected, nir_marks in cases:
            with self.subTest(fixture=fixture):
                fx = FIXTURES / fixture
                r = run_loader(["--direct-dylib", str(fx), "fragment", "--allow-textures", "--dump-isa"],
                               self._direct_env())
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                st, direct_isa = parse_direct_output(r.stdout)
                self.assertIsNotNone(st, r.stdout)
                for k, v in expected.items():
                    self.assertEqual(st.get(k), v, f"{k} mismatch on {fixture}: {st}")
                self.assertTrue(direct_isa, f"missing direct ISA on {fixture}")
                self.assertEqual(direct_isa[-1], 0xBFB00000, f"{fixture} missing s_endpgm")
                if fixture == "phase13_depth2d_compare.ll":
                    # A shadow compare lowers to the depth-compare MIMG form (0x090), never plain 0x07C
                    # image_sample, so only the comparator opcode is required here.
                    self.assertTrue(any((w & 0xFFFF0000) == 0xF0900000 for w in direct_isa),
                                    f"{fixture} missing depth-compare MIMG sample (0x090)")
                else:
                    self.assertTrue(any((w & 0xFFFF0000) == 0xF07C0000 for w in direct_isa),
                                    f"{fixture} missing MIMG image_sample")

                p1_isa, _ = run_phase1_isa(fx, (16, 16, 1), allow_textures=True, stage="fragment")
                self.assertEqual(direct_isa, p1_isa, f"ISA mismatch on {fixture}")

                nir = run_phase1_nir(fx, allow_textures=True, stage="fragment")
                for mark in nir_marks:
                    self.assertIn(mark, nir, f"{fixture} NIR missing {mark!r}")

        depth_fx = FIXTURES / "phase13_depth2d_compare.ll"
        r = run_loader(["--compile-graphics", str(depth_fx), "fragment", "--allow-textures", "--dump-isa"],
                       self._gfx_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, load_isa = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(st["reason"], "0", st)
        self.assertEqual(st["reason_name"], "ok", st)
        self.assertEqual(st["has_textures"], "1", st)
        self.assertEqual(st["n_textures"], "1", st)
        self.assertEqual(st["n_samplers"], "1", st)
        self.assertEqual(st["user_sgprs"], "2", st)
        self.assertEqual(st["desc_sgpr"], "0x0", st)
        self.assertEqual(st["num_inputs"], "1", st)
        self.assertEqual(st["num_outputs"], "1", st)
        self.assertEqual(tel["graphics_attempts"], "1", tel)
        self.assertEqual(tel["graphics_hits"], "1", tel)
        self.assertEqual(tel["graphics_unsupported_fallbacks"], "0", tel)
        self.assertEqual(tel["graphics_compile_failures"], "0", tel)
        self.assertEqual(tel["dlopen_ok"], "1", tel)
        p1_isa, _ = run_phase1_isa(depth_fx, (16, 16, 1), allow_textures=True, stage="fragment")
        self.assertEqual(load_isa, p1_isa, "depth2d compare loader/phase1 ISA mismatch")

        for fixture in ("phase13_gfx_ps_tex3d.ll", "phase13_gfx_ps_cube.ll"):
            with self.subTest(fail_closed=fixture):
                fx = FIXTURES / fixture
                r = run_loader(["--compile-graphics", str(fx), "fragment", "--allow-textures"],
                               self._gfx_env())
                self.assertNotEqual(r.returncode, 0, f"{fixture} must fail closed at runtime")
                st, tel, _ = parse_gfx_output(r.stdout + r.stderr)
                self.assertEqual(st["rc"], "-6", st)
                self.assertEqual(st["reason_name"], "unsupported_feature", st)
                self.assertIn("AIR texture3d/texturecube graphics descriptors are not supported at runtime (fail closed)",
                              st.get("diag", ""), st)
                self.assertEqual(tel["graphics_attempts"], "1", tel)
                self.assertEqual(tel["graphics_hits"], "0", tel)
                self.assertEqual(tel["graphics_unsupported_fallbacks"], "1", tel)
                self.assertEqual(tel["graphics_compile_failures"], "0", tel)
                self.assertEqual(tel["dlopen_ok"], "0", tel)

    def test_phase13_array_ref_runtime_guards_with_real_dylib(self):
        base = (
            "; SPDX-License-Identifier: MIT\n"
            "; synthetic runtime guard probe\n"
            'target triple = "air64-apple-macosx15.0.0"\n'
            "define void @probe() {\n"
            "entry:\n"
            "  ret void\n"
            "}\n"
        )
        with tempfile.TemporaryDirectory() as td:
            cfile = Path(td) / "array_ref_compute.ll"
            cfile.write_text("; array_ref<texture2d<float, sample>>\n" + base, encoding="utf-8")
            r = run_loader(["--compile", str(cfile), "16", "16", "1", "--tex-flag"],
                           self._compute_loader_env())
            self.assertNotEqual(r.returncode, 0)
            st, tel, _ = parse_compute_output(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "-6", st)
            self.assertIn("AIR array_ref texture descriptors are not supported at runtime (fail closed)",
                          st.get("diag", ""), st)
            self.assertEqual(tel["dlopen_ok"], "0", tel)
            self.assertEqual(tel["unsupported_fallbacks"], "1", tel)
            self.assertEqual(tel["compile_failures"], "0", tel)

            gfile = Path(td) / "array_ref_gfx.ll"
            gfile.write_text("; array_ref<texture2d_array<float, sample>>\n" + base, encoding="utf-8")
            r = run_loader(["--compile-graphics", str(gfile), "fragment", "--allow-textures"],
                           self._gfx_env())
            self.assertNotEqual(r.returncode, 0)
            st, tel, _ = parse_gfx_output(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "-6", st)
            self.assertEqual(st["reason_name"], "unsupported_feature", st)
            self.assertIn("AIR array_ref graphics texture descriptors are not supported at runtime (fail closed)",
                          st.get("diag", ""), st)
            self.assertEqual(tel["graphics_unsupported_fallbacks"], "1", tel)
            self.assertEqual(tel["graphics_compile_failures"], "0", tel)
            self.assertEqual(tel["dlopen_ok"], "0", tel)

            # Buffer-only array_ref<void> must not be over-blocked by the texture array_ref guard.
            vfile = Path(td) / "array_ref_void.ll"
            vfile.write_text("; array_ref<void>\n" + base, encoding="utf-8")
            r = run_loader(["--compile", str(vfile), "16", "16", "1"],
                           self._compute_loader_env())
            _, tel, _ = parse_compute_output(r.stdout + r.stderr)
            self.assertEqual(tel["dlopen_ok"], "1", tel)
            self.assertEqual(tel["unsupported_fallbacks"], "0", tel)


if __name__ == "__main__":
    unittest.main(verbosity=2)
