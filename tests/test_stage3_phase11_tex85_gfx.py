#!/usr/bin/env python3
"""Gate Stage 3 Phase 11: 2D texture coverage push (85%+) and graphics VS/PS expansion.

Always-on (no-Mesa) tests verify:
  * air_nir_frontend.c contains the Phase 11 2D-array and depth2d metadata/lowering cases, expanded
    wide-vector cap (AIR_WIDE_VEC_MAX 128) and long mangled helper name support (AIR_FN_NAME_MAX 1024);
  * non-2D metadata handles (texture3d/texturecube/texture1d/array_ref/imageblock) remain fail-closed in
    the front end, and the runtime loader keeps its pre-dlopen texture2d_array gate when TEX is unset/0
    (Phase 12 wires runtime opt-in only for NVMTL_AIR_COMPILER_TEX=1);
  * Phase 11 hand-written MIT synthetic fixtures (phase11_tex2d_array_f32.ll, phase11_depth2d_f32.ll,
    phase11_gfx_ps_depth.ll) exist, carry SPDX-License-Identifier: MIT, and are well formed;
  * Makefile Phase 11 targets exist, the phase11 dry-run skips cleanly without Mesa, and the new test is
    wired into the default test target;
  * Strict RAW-text privacy audit across Phase 11 files (zero proprietary markers, user paths, or cache
    paths) and the Phase 11 doc carries the required Release/Debug and fail-closed coverage notes.

When MESA_DIR and MESA_BUILD are set, builds libnullarc_air_nir.dylib + air_nir_phase1 and verifies:
  * nm -gU exports ONLY the exact 6 ABI symbols (3 compute v1 + 3 graphics v2);
  * otool -L links ONLY the exact 3 system libraries (/usr/lib/{libc++.1,libSystem.B,libz.1}.dylib);
  * phase11_tex2d_array_f32.ll compiles G2/G4 through air_nir_phase1 --allow-textures; the runtime
    loader rejects it fail-closed for TEX unset/0 (rc=-6, dlopen_ok=0, compile_failures=0) and, after
    the Phase 12 opt-in wiring, compiles it with NVMTL_AIR_COMPILER_TEX=1 (rc=0, layout_ok=1, exact
    ISA parity against air_nir_phase1);
  * phase11_depth2d_f32.ll compiles through the opt-in loader with NVMTL_AIR_COMPILER_TEX=1 to Wave32
    GFX11 ISA (MIMG image_load/tg4, s_endpgm) with exact dword-for-dword parity against air_nir_phase1,
    and fails closed when TEX is unset or 0;
  * phase11_gfx_ps_depth.ll compiles as a fragment shader (--stage=fragment --allow-graphics
    --allow-textures) with G2 PASS and zero diagnostics, and fails closed without --allow-textures.
"""
from pathlib import Path
import os
import re
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
POC_DIR = ROOT / "tools/stage3_air_nir_poc"
FIXTURES = ROOT / "tests/fixtures/stage3_air"
ABI_H = ROOT / "src/nmplugin/nvmtl_air_nir_abi.h"
LOADER_C = ROOT / "src/nmplugin/nvmtl_air_nir_loader.c"
PM4_C = ROOT / "src/nmplugin/nvmtl_pm4_compute.c"
NATIVE_C = ROOT / "src/nmplugin/nvmtl_native_compute.c"
FRONTEND_C = POC_DIR / "air_nir_frontend.c"
DYLIB = POC_DIR / "libnullarc_air_nir.dylib"
DYLIB_BUILD = POC_DIR / "build_dylib.sh"
BUILD_SH = POC_DIR / "build.sh"
PHASE1_BIN = POC_DIR / "air_nir_phase1"
LOADER_TEST_C = ROOT / "tests/test_air_nir_loader.c"
LOADER_BIN = ROOT / "build/tests/test_air_nir_loader"
DOC = ROOT / "docs/STAGE3-AIR-NIR-PHASE11-TEX85-GFX.md"
MAKEFILE = ROOT / "Makefile"

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")

PHASE11_FIXTURES = [
    "phase11_tex2d_array_f32.ll",
    "phase11_depth2d_f32.ll",
    "phase11_gfx_ps_depth.ll",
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


def ensure_loader_bin() -> Path:
    srcs = [LOADER_TEST_C, LOADER_C, ROOT / "src/nmplugin/nvmtl_air_nir_loader.h",
            ABI_H, PM4_C, NATIVE_C]
    if LOADER_BIN.is_file():
        bm = LOADER_BIN.stat().st_mtime
        if all(not p.exists() or p.stat().st_mtime <= bm for p in srcs):
            return LOADER_BIN
    LOADER_BIN.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-Isrc/nmplugin",
        str(LOADER_TEST_C), str(LOADER_C), str(PM4_C), str(NATIVE_C), "-o", str(LOADER_BIN),
    ]
    subprocess.run(cmd, check=True, cwd=str(ROOT))
    return LOADER_BIN


def run_loader(args, env_extra=None):
    binp = ensure_loader_bin()
    return subprocess.run([str(binp)] + list(args), capture_output=True, text=True,
                          cwd=str(ROOT), env=clean_env(env_extra))


def parse_kv(line: str):
    out = {}
    for tok in line.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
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


def run_phase1_isa(fixture: Path, tg, allow_textures: bool):
    cmd = [str(PHASE1_BIN), "--dump-isa", f"--fixture={fixture}", f"--tg={tg[0]},{tg[1]},{tg[2]}"]
    if allow_textures:
        cmd.insert(1, "--allow-textures")
    r = subprocess.run(cmd, capture_output=True, text=True, cwd=str(ROOT))
    if r.returncode != 0:
        raise AssertionError(f"air_nir_phase1 failed on {fixture.name}: {r.stdout}\n{r.stderr}")
    isa_part = r.stdout.split("---- ISA")[1].split("G4 ")[0]
    words = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{8})", isa_part)]
    return words, r.stdout


class Phase11ContractTests(unittest.TestCase):
    def test_frontend_phase11_lowerings_present(self):
        fe = read(FRONTEND_C)
        for needle in (
            "AIR_INTR_READ_TEXTURE_2D_ARRAY",
            "AIR_INTR_WRITE_TEXTURE_2D_ARRAY",
            "AIR_INTR_SAMPLE_TEXTURE_2D_ARRAY",
            "AIR_INTR_GATHER_TEXTURE_2D_ARRAY",
            "AIR_INTR_GET_WIDTH_TEXTURE_2D_ARRAY",
            "AIR_INTR_GET_HEIGHT_TEXTURE_2D_ARRAY",
            "AIR_INTR_GET_ARRAY_SIZE_TEXTURE_2D_ARRAY",
            "AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_2D_ARRAY",
            "AIR_INTR_READ_DEPTH_2D",
            "AIR_INTR_SAMPLE_DEPTH_2D",
            "AIR_INTR_GATHER_DEPTH_2D",
            "AIR_INTR_GET_WIDTH_DEPTH_2D",
            "AIR_INTR_GET_HEIGHT_DEPTH_2D",
            "AIR_INTR_GET_NUM_MIP_LEVELS_DEPTH_2D",
            "air_tex_load_tdesc",
            "air_tex_load_sdesc",
            "air_tex_take_offset",
            "air_tex_add_coord_offset",
            "air_tex_finish",
            "nir_bindless_image_load",
            "nir_bindless_image_store",
            "nir_texop_tg4",
            "image_array = true",
            "AIR_FN_NAME_MAX 1024",
            "AIR_WIDE_VEC_MAX 128",
        ):
            self.assertIn(needle, fe, needle)

    def test_frontend_forbidden_kinds_stay_fail_closed(self):
        fe = read(FRONTEND_C)
        for needle in (
            'md_has(anode, "texturecube_array")',
            'md_has(anode, "texture1d")',
            'md_has(anode, "array_ref")',
            'md_has_key(anode, "air.imageblock")',
            "argument %ld is a non-2D AIR texture, which is not yet supported",
            "fragment render target 1 without render target 0 with discard is not supported",
        ):
            self.assertIn(needle, fe, needle)
        self.assertNotIn('md_has(anode, "texture2d_array")', fe,
                         "texture2d_array metadata must now be modelled in the front end")
        self.assertIn('AIR_INTR_SAMPLE_TEXTURE_3D', fe, "Phase 13 models texture3d in frontend")
        self.assertIn('AIR_INTR_SAMPLE_TEXTURE_CUBE', fe, "Phase 13 models texturecube in frontend")

    def test_loader_rejects_texture2d_array_fail_closed(self):
        lc = read(LOADER_C)
        self.assertIn('strstr(ll, "texture2d_array")', lc)
        self.assertIn("AIR texture2d_array descriptors are not supported at runtime (fail closed)", lc)
        self.assertIn('air_mem_find(c, clen, "texture2d_array")', lc)
        self.assertIn("NVMTL_AIR_NIR_ERR_UNSUPPORTED", lc)

    def test_abi_and_label_invariants_preserved(self):
        fe = read(FRONTEND_C)
        abi = read(ABI_H)
        self.assertIn("#define MAX_LABELS 8192", fe)
        self.assertRegex(abi, r"#define\s+NULLARC_AIR_NIR_ABI_VERSION\s+1u")
        self.assertRegex(abi, r"#define\s+NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION\s+2u")

    def test_phase11_fixtures_exist_mit_and_well_formed(self):
        for name in PHASE11_FIXTURES:
            p = FIXTURES / name
            self.assertTrue(p.is_file(), f"missing fixture {p}")
            txt = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", txt, name)
            self.assertIn('target triple = "air64-apple-macosx15.0.0"', txt, name)
        arr = read(FIXTURES / "phase11_tex2d_array_f32.ll")
        self.assertIn("!air.kernel = !{!0}", arr)
        for decl in ("air.sample_texture_2d_array", "air.read_texture_2d_array",
                     "air.write_texture_2d_array", "air.gather_texture_2d_array",
                     "air.get_array_size_texture_2d_array"):
            self.assertIn(decl, arr, decl)
        self.assertIn("texture2d_array<float, access::sample>", arr)
        self.assertIn("texture2d_array<float, access::write>", arr)
        dep = read(FIXTURES / "phase11_depth2d_f32.ll")
        self.assertIn("!air.kernel = !{!0}", dep)
        for decl in ("air.read_depth_2d.i16.f32", "air.gather_depth_2d.v4f32",
                     "air.get_width_depth_2d", "air.get_height_depth_2d",
                     "air.get_num_mip_levels_depth_2d"):
            self.assertIn(decl, dep, decl)
        self.assertIn("depth2d<float, read>", dep)
        ps = read(FIXTURES / "phase11_gfx_ps_depth.ll")
        self.assertIn("!air.fragment = !{!0}", ps)
        self.assertIn("air.sample_depth_2d.f32", ps)
        self.assertIn("depth2d<float, sample>", ps)

    def test_asan_ubsan_loader_unit_suite_passes(self):
        r = run_loader([])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("PASS", r.stdout)

    def test_makefile_phase11_targets(self):
        mk = read(MAKEFILE)
        self.assertIn("check-stage3-air-nir-phase11:", mk)
        self.assertIn("test-stage3-phase11:", mk)
        self.assertIn("stage3-air-nir-phase11-dry-run:", mk)
        self.assertIn("tests/test_stage3_phase11_tex85_gfx.py", mk)
        start = mk.index("stage3-air-nir-phase11-dry-run:")
        block = mk[start:start + 900]
        self.assertIn("skipping", block)
        self.assertNotIn("--live", block)

    def test_dry_run_skips_without_mesa(self):
        r = subprocess.run(["make", "stage3-air-nir-phase11-dry-run", "MESA_DIR=", "MESA_BUILD="],
                           capture_output=True, text=True, cwd=str(ROOT))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("skipping", r.stdout + r.stderr)

    def test_phase11_doc_and_raw_privacy_audit(self):
        audit = ROOT / ".github" / "scripts" / "privacy_audit.py"
        targets = [FIXTURES / n for n in PHASE11_FIXTURES]
        if DOC.is_file():
            targets.append(DOC)
            doc = read(DOC)
            for needle in ("Phase 11", "texture2d_array", "depth2d", "Pure-2D", "Release", "Debug",
                           "MAX_LABELS 8192", "6 exported symbols", "strictly offline"):
                self.assertIn(needle, doc, needle)
        else:
            self.fail(f"missing Phase 11 doc {DOC}")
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
class Phase11MesaIntegrationTests(unittest.TestCase):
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

    def test_phase11_array_fixture_frontend_g2_and_loader_opt_in(self):
        fx = FIXTURES / "phase11_tex2d_array_f32.ll"
        r = subprocess.run([str(PHASE1_BIN), f"--fixture={fx}", "--allow-textures"],
                           capture_output=True, text=True, cwd=str(ROOT))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("PASS", r.stdout)
        self.assertNotIn("FAIL", r.stdout)
        isa, _ = run_phase1_isa(fx, (16, 16, 1), allow_textures=True)
        self.assertEqual(isa[-1], 0xBFB00000, "array fixture missing s_endpgm")
        self.assertTrue(any((w & 0xFFFF0000) == 0xF0000000 for w in isa))

        base_env = {
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_COMPILER": "nir",
            "NVMTL_AIR_NIR_DYLIB": str(DYLIB),
        }
        # Default and explicit-off TEXTURE opt-in remain fail-closed before dlopen.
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

        # Phase 12 runtime opt-in: NVMTL_AIR_COMPILER_TEX=1 admits texture2d_array descriptors.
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

    def test_phase11_depth_fixture_loader_opt_in_and_isa_parity(self):
        fx = FIXTURES / "phase11_depth2d_f32.ll"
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
            self.assertNotEqual(r.returncode, 0, f"depth fixture must fail closed when TEX={tex_val}")
            st, tel, _ = parse_compute_output(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "-6", f"TEX={tex_val}: {st}")
            self.assertEqual(tel["unsupported_fallbacks"], "1", f"TEX={tex_val}: {tel}")
            self.assertEqual(tel["dlopen_ok"], "0", f"TEX={tex_val} must not dlopen")

        env = dict(base_env)
        env["NVMTL_AIR_COMPILER_TEX"] = "1"
        r = run_loader(["--compile", str(fx), "16", "16", "1", "--tex-flag", "--dump-isa"], env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_compute_output(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(st["layout_valid"], "1", st)
        self.assertEqual(st["layout_ok"], "1", st)
        self.assertEqual(st["ib_checks_ok"], "1", st)
        self.assertEqual(st["has_textures"], "1", st)
        self.assertEqual(st["n_textures"], "1", st)
        self.assertEqual(st["n_samplers"], "1", st)
        self.assertEqual(st["user_sgpr"], "4", st)
        self.assertEqual(st["desc_sgpr"], "0x2", st)
        self.assertEqual(st["desc_bytes"], "64", st)
        self.assertEqual(tel["hits"], "1", tel)
        self.assertEqual(tel["compile_failures"], "0", tel)
        self.assertEqual(isa[-1], 0xBFB00000, "depth fixture missing GFX11 s_endpgm")
        self.assertTrue(any((w & 0xFFFF0000) == 0xF0000000 for w in isa),
                        "depth fixture missing image_load MIMG")
        self.assertTrue(any((w & 0xFFFF0000) == 0xF0C80000 for w in isa),
                        "depth fixture missing tg4 MIMG")
        p1_isa, _ = run_phase1_isa(fx, (16, 16, 1), allow_textures=True)
        self.assertEqual(isa, p1_isa, "depth fixture ISA mismatch between loader and air_nir_phase1")

    def test_phase11_gfx_ps_depth_fragment_g2_and_fail_closed_without_tex(self):
        fx = FIXTURES / "phase11_gfx_ps_depth.ll"
        r = subprocess.run([str(PHASE1_BIN), f"--fixture={fx}", "--stage=fragment",
                            "--allow-graphics", "--allow-textures", "--quiet"],
                           capture_output=True, text=True, cwd=str(ROOT))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        combined = r.stdout + r.stderr
        self.assertIn("PASS", combined)
        self.assertNotIn("FAIL", combined)
        self.assertIn("tex=1", combined)
        r2 = subprocess.run([str(PHASE1_BIN), f"--fixture={fx}", "--stage=fragment",
                             "--allow-graphics"],
                            capture_output=True, text=True, cwd=str(ROOT))
        self.assertNotEqual(r2.returncode, 0, "fragment depth fixture must require --allow-textures")
        self.assertIn("FAIL", r2.stdout + r2.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
