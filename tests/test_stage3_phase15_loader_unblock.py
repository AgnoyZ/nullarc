#!/usr/bin/env python3
"""Gate Stage 3 Phase 15 (Wave 7A / P11-1): Controlled opt-in loader unblocking for
Function Constants (FC), Argument Buffers / Bindless, and texture3d/texturecube,
Metal API FC marshaling across the existing 6-export / 3-dep dylib ABI, and
docs/roadmap.md refresh.

Always-on (no-Mesa) tests verify:
  * Phase 15 opt-in env flags (NVMTL_AIR_COMPILER_PHASE15, _FC, _ARGBUF, _TEX3D),
    pure selection helpers, and Metal FC marshaling exist in nvmtl_air_nir_loader.{h,c};
  * Versioned additive extended options structs (nullarc_air_nir_opts_ex /
    nullarc_air_nir_graphics_opts_ex_t) preserve Compute ABI v1, Graphics ABI v2,
    MAX_LABELS 8192, kKextBuild 36, and exact 6-symbol export list in build_dylib.sh;
  * Minimal Metal API wiring in NVMTLObjects.h/m, NVMTLDevice.m, nvmtl_vk.h/c;
  * ASan/UBSan test_air_nir_loader unit suite passes (default OFF refusal + Phase 15
    granular/master opt-in unblocking + fail-closed unsupported features & FC marshaling);
  * Makefile Phase 15 targets exist and stage3-air-nir-phase15-dry-run skips cleanly
    with exit 0 when MESA_DIR/MESA_BUILD are unset (never passes --live);
  * docs/roadmap.md reflects the shipped v0.8.0 (46927cb5) baseline and the approved
    v0.9.0 / Wave 7 four-track roadmap with zero PII.

When MESA_DIR and MESA_BUILD are set, builds libnullarc_air_nir.dylib + air_nir_phase1
and verifies:
  * Exact 6 exported symbols (nm -gU) and exact 3 /usr/lib system deps (otool -L);
  * Default OFF regression check: FC, ArgBuf, and 3D/Cube still return rc=-6 pre-dlopen;
  * Opt-in FC (NVMTL_AIR_COMPILER_FC=1 and NVMTL_AIR_COMPILER_PHASE15=1): Metal typed FC
    marshaling compiles phase14_funcconst_fold.ll end-to-end through nvmtl_air_nir_compile_ex
    with distinct specialized GFX11 ISA for different constant values, bit-exact parity with
    air_nir_phase1, valid PM4 IB, and graphics FC specialization through compile_graphics_ex;
  * Opt-in ArgBuf (NVMTL_AIR_COMPILER_ARGBUF=1 and PHASE15=1): phase14_argbuf_bindless.ll
    and graphics argbuf compile end-to-end with layout_valid=1, has_argbuf=1, bit-exact ISA
    parity, and out-of-range argbuf bindings fail closed (rc=-6);
  * Opt-in 3D/Cube (NVMTL_AIR_COMPILER_TEX3D=1 and PHASE15=1): phase13_tex3d_f32.ll,
    phase13_texcube_f32.ll, phase13_gfx_ps_tex3d.ll, and phase13_gfx_ps_cube.ll compile
    end-to-end through the loader with bit-exact ISA parity and valid metadata;
  * Unsupported features (clip_distance/layer/viewport, raytracing, mesh, patch,
    texturecube_array, texture1d, malformed/unmapped FC payloads) stay fail-closed (rc=-6).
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
NATIVE_C = ROOT / "src/nmplugin/nvmtl_native_compute.c"
NVMTL_OBJ_H = ROOT / "src/nmplugin/NVMTLObjects.h"
NVMTL_OBJ_M = ROOT / "src/nmplugin/NVMTLObjects.m"
NVMTL_DEV_M = ROOT / "src/nmplugin/NVMTLDevice.m"
NVMTL_VK_H = ROOT / "src/nmplugin/nvmtl_vk.h"
NVMTL_VK_C = ROOT / "src/nmplugin/nvmtl_vk.c"
FRONTEND_C = POC_DIR / "air_nir_frontend.c"
DYLIB_C = POC_DIR / "air_nir_dylib.c"
DYLIB = POC_DIR / "libnullarc_air_nir.dylib"
DYLIB_BUILD = POC_DIR / "build_dylib.sh"
BUILD_SH = POC_DIR / "build.sh"
PHASE1_BIN = POC_DIR / "air_nir_phase1"
LOADER_TEST_C = ROOT / "tests/test_air_nir_loader.c"
LOADER_BIN = ROOT / "build/tests/test_air_nir_loader"
PHX_TABLES_H = ROOT / "src/phxbringup/v2/PhxV2Tables.h"
ROADMAP_MD = ROOT / "docs/roadmap.md"
MAKEFILE = ROOT / "Makefile"

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")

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
    env = {
        k: v
        for k, v in os.environ.items()
        if not k.startswith("NVMTL_")
        and not k.startswith("NULLARC_AIR_")
        and k not in ("AIR_NIR_DUMP_NIR", "AIR_SCAN_VERBOSE")
    }
    if extra:
        env.update(extra)
    return env


def ensure_loader_bin() -> Path:
    srcs = [LOADER_TEST_C, LOADER_C, LOADER_H, ABI_H, PM4_C, NATIVE_C]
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
    subprocess.run(cmd, check=True, cwd=str(ROOT), env=clean_env())
    return LOADER_BIN


def run_loader(args, env_extra=None):
    binp = ensure_loader_bin()
    env = clean_env(env_extra)
    env["ASAN_OPTIONS"] = "detect_leaks=0"
    return subprocess.run(
        [str(binp)] + list(args), capture_output=True, text=True, cwd=str(ROOT), env=env
    )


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


def run_phase1(fixture: Path, tg=(16, 16, 1), allow_textures: bool = False, stage: str = "",
               env_extra=None):
    cmd = [str(PHASE1_BIN), "--dump-isa", f"--fixture={fixture}"]
    if stage:
        cmd.extend([f"--stage={stage}", "--allow-graphics"])
    else:
        cmd.append(f"--tg={tg[0]},{tg[1]},{tg[2]}")
    if allow_textures:
        cmd.append("--allow-textures")
    r = subprocess.run(cmd, capture_output=True, text=True, cwd=str(ROOT), env=clean_env(env_extra))
    if r.returncode != 0:
        raise AssertionError(f"air_nir_phase1 failed: {r.stdout}\n{r.stderr}")
    isa_part = r.stdout.split("---- ISA")[1]
    if "G4 " in isa_part:
        isa_part = isa_part.split("G4 ")[0]
    return [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{8})", isa_part)]


class Phase15ContractTests(unittest.TestCase):
    def test_phase15_abi_and_loader_surface(self):
        abi = read(ABI_H)
        lh = read(LOADER_H)
        lc = read(LOADER_C)
        dy = read(DYLIB_C)
        fe = read(FRONTEND_C)
        for needle in (
            "NULLARC_AIR_NIR_ABI_VERSION 1u",
            "NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION       2u",
            "NULLARC_AIR_NIR_MAX_FC_SPECS",
            "nullarc_air_nir_fc_spec_t",
            "nullarc_air_nir_opts_ex",
            "nullarc_air_nir_graphics_opts_ex_t",
            "NULLARC_AIR_NIR_EXT_FLAG_ALLOW_FC",
            "NULLARC_AIR_NIR_EXT_FLAG_ALLOW_ARGBUF",
            "NULLARC_AIR_NIR_EXT_FLAG_ALLOW_TEX3D",
        ):
            self.assertIn(needle, abi, needle)
        for needle in (
            '"NVMTL_AIR_COMPILER_PHASE15"',
            '"NVMTL_AIR_COMPILER_FC"',
            '"NVMTL_AIR_COMPILER_ARGBUF"',
            '"NVMTL_AIR_COMPILER_TEX3D"',
            "NVMTL_AIR_NIR_TEX_KIND_TEXTURE_3D",
            "NVMTL_AIR_NIR_TEX_KIND_TEXTURE_CUBE",
            "nvmtl_air_nir_phase15_enabled",
            "nvmtl_air_nir_fc_enabled",
            "nvmtl_air_nir_argbuf_enabled",
            "nvmtl_air_nir_tex3d_enabled",
            "nvmtl_air_nir_fc_marshal_metal",
            "nvmtl_air_nir_compile_ex",
            "nvmtl_air_nir_compile_graphics_ex",
        ):
            self.assertIn(needle, lh, needle)
        for needle in (
            "air_ll_mentions_unsupported_runtime_feature",
            "nvmtl_air_nir_fc_marshal_metal",
            "nvmtl_air_nir_compile_ex",
            "nvmtl_air_nir_compile_graphics_ex",
            "nullarc_air_nir_opts_ex",
            "nullarc_air_nir_graphics_opts_ex_t",
        ):
            self.assertIn(needle, lc, needle)
        self.assertIn("unpack_fc_specs", dy)
        self.assertIn("nullarc_air_nir_opts_ex", dy)
        self.assertIn("nullarc_air_nir_graphics_opts_ex_t", dy)
        self.assertIn("fc_abi_type_matches", fe)
        self.assertIn("#define MAX_LABELS 8192", fe)
        self.assertRegex(
            read(PHX_TABLES_H), r"static\s+constexpr\s+uint32_t\s+kKextBuild\s*=\s*36\s*;"
        )

    def test_metal_api_fc_dispatch_wiring(self):
        self.assertIn("_airFcSpecs", read(NVMTL_OBJ_H))
        obj_m = read(NVMTL_OBJ_M)
        self.assertIn("nvmtl_air_nir_fc_marshal_metal", obj_m)
        self.assertIn("nvmtl_air_nir_fc_enabled", obj_m)
        self.assertIn("_airFcSpecs", obj_m)
        self.assertIn("nvmtl_vk_compute_pipeline_attach_air_fc", read(NVMTL_DEV_M))
        self.assertIn("nvmtl_vk_compute_pipeline_attach_air_fc", read(NVMTL_VK_H))
        vk_c = read(NVMTL_VK_C)
        self.assertIn("nvmtl_air_nir_compile_ex", vk_c)
        self.assertIn("nvmtl_air_nir_tex3d_enabled", vk_c)

    def test_wave18a_fc_graduation_gate_contract(self):
        """Wave 18A-2 (Item 270): FC stays exact-"1" opt-in; the G2 hand-off uses the loader's single FC gate
        (NVMTL_AIR_COMPILER_FC=0 overrides PHASE15=1); FC metadata stays fail-closed before dlopen."""
        lc = read(LOADER_C)
        lh = read(LOADER_H)
        om = read(NVMTL_OBJ_M)
        self.assertIn("int nvmtl_air_nir_fc_selected(const char *phase15_env, const char *fc_env)", lc)
        self.assertIn("if (granular_env[0] == '0' && granular_env[1] == '\\0')", lc)
        self.assertIn("int nvmtl_air_nir_fc_enabled(void)", lh)
        self.assertIn("(air_ll_mentions_function_constants(ll) || has_fc_input) && !allow_fc", lc)
        start = om.index("int nvmtl_g2_pipeline_fc_specs(")
        end = om.index("\n}", start)
        body = om[start:end]
        self.assertIn("if (!nvmtl_air_nir_fc_enabled())", body)
        self.assertIn("stage3_fc_optin = nvmtl_air_nir_fc_enabled() &&", om)
        self.assertIn("test_wave18a_fc_gate_audit", read(LOADER_TEST_C))

    def test_wave18b_fc_hardening_contract(self):
        """Wave 18B (Item 272): G1 FC gate parity, unsupported FC type fail-closed guard, and FC matrix
        fixtures/tests stay offline and default-OFF."""
        lc = read(LOADER_C)
        lh = read(LOADER_H)
        g1 = read(ROOT / "src/nmplugin/nvmtl_native_render_g1_runtime.c")
        for needle in (
            "air_fc_type_name_supported",
            "air_fc_metadata_types_supported",
            "AIR function constant type '%.*s' is not supported at runtime (fail closed)",
            "AIR function constant metadata node %.*s is missing (fail closed)",
        ):
            self.assertIn(needle, lc, needle)
        self.assertIn("(double/struct/array/matrix)", lh)
        self.assertIn("return nvmtl_air_nir_fc_selected(phase15_env, fc_env);", g1)
        ltc = read(LOADER_TEST_C)
        for needle in (
            "test_wave18b_fc_gate_and_type_guard",
            "test_wave18b_fc_cache_key_distinctness",
            "w18b_fc_cache_key",
        ):
            self.assertIn(needle, ltc, needle)
        for fx in (
            "phase18_gfx_vs_fc_types.ll",
            "phase18_gfx_ps_fc_types.ll",
            "phase18_gfx_ps_fc_multi.ll",
            "phase18_gfx_ps_fc_defined.ll",
            "phase18_compute_fc_types.ll",
            "phase18_fc_unsupported_double.ll",
            "phase18_fc_unsupported_struct.ll",
            "phase18_fc_unsupported_array.ll",
            "phase18_fc_unsupported_matrix.ll",
            "phase18_compute_fc_unsupported_double.ll",
        ):
            self.assertTrue((FIXTURES / fx).is_file(), f"missing FC matrix fixture {fx}")

    def test_asan_ubsan_loader_unit_suite_passes(self):
        r = run_loader([])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("PASS", r.stdout)
        ltc = read(LOADER_TEST_C)
        for needle in (
            "test_phase15_selection_rules",
            "test_phase15_fc_metal_marshaling",
            "test_phase15_opt_in_unblocks_and_unsupported_stays_closed",
            "test_phase15_tex3d_cube_layout_slot_validation",
            "test_wave18b_fc_gate_and_type_guard",
            "test_wave18b_fc_cache_key_distinctness",
        ):
            self.assertIn(needle, ltc, needle)

    def test_makefile_phase15_targets_and_dry_run_skip(self):
        mk = read(MAKEFILE)
        self.assertIn("check-stage3-air-nir-phase15:", mk)
        self.assertIn("test-stage3-phase15:", mk)
        self.assertIn("stage3-air-nir-phase15-dry-run:", mk)
        start = mk.index("stage3-air-nir-phase15-dry-run:")
        block = mk[start:start + 900]
        self.assertIn("skipping", block)
        self.assertNotIn("--live", block)
        r = subprocess.run(
            ["make", "stage3-air-nir-phase15-dry-run", "MESA_DIR=", "MESA_BUILD="],
            capture_output=True, text=True, cwd=str(ROOT),
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("skipping", r.stdout + r.stderr)

    def test_roadmap_refreshed_and_zero_pii(self):
        rm = read(ROADMAP_MD)
        for needle in (
            "v0.8.0",
            "46927cb5",
            "0x803",
            "9",
            "39/39",
            "v0.9.0",
            "Wave 7",
            "Track A",
            "Track B",
            "Track C",
            "Track D",
            "P10-1",
            "P10-2",
            "P10-3a",
            "P10-3b",
            "P11-1",
            "P11-2",
            "P12-1",
            "P12-2",
            "P12-3",
            "NVMTL_AIR_COMPILER_PHASE15=1",
            "Explicitly Out of Scope / Deferred",
        ):
            self.assertIn(needle, rm, f"docs/roadmap.md missing {needle!r}")
        self.assertNotIn("Active Roadmap (`v0.5.0` Track)", rm)
        forbidden = [
            re.compile("/" + "Users/"),
            re.compile("Library/Caches/" + "nvmtl"),
        ]
        for p in (ROADMAP_MD, ABI_H, LOADER_H, LOADER_C, LOADER_TEST_C, Path(__file__)):
            txt = read(p)
            for pat in forbidden:
                self.assertIsNone(pat.search(txt), f"privacy violation {pat.pattern!r} in {p}")


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set")
class Phase15MesaIntegrationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        env = os.environ.copy()
        subprocess.run(["nice", "-n", "15", "sh", str(DYLIB_BUILD), str(DYLIB)],
                       check=True, cwd=str(ROOT), env=env)
        subprocess.run(["nice", "-n", "15", "sh", str(BUILD_SH)],
                       check=True, cwd=str(ROOT), env=env)

    def _compute_env(self, extra=None):
        env = {
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_COMPILER": "nir",
            "NVMTL_AIR_NIR_DYLIB": str(DYLIB),
        }
        if extra:
            env.update(extra)
        return env

    def _gfx_env(self, extra=None):
        env = {
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_GRAPHICS_COMPILER": "nir",
            "NVMTL_AIR_NIR_DYLIB": str(DYLIB),
        }
        if extra:
            env.update(extra)
        return env

    def test_dylib_abi_six_exports_three_deps(self):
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

    def test_default_off_zero_regression_refusals(self):
        for fx_name, args in (
            ("phase14_funcconst_fold.ll", ["--compile", str(FIXTURES / "phase14_funcconst_fold.ll"), "16", "16", "1"]),
            ("phase14_argbuf_bindless.ll", ["--compile", str(FIXTURES / "phase14_argbuf_bindless.ll"), "16", "16", "1"]),
            ("phase13_tex3d_f32.ll", ["--compile", str(FIXTURES / "phase13_tex3d_f32.ll"), "16", "16", "1", "--tex-flag"]),
            ("phase13_texcube_f32.ll", ["--compile", str(FIXTURES / "phase13_texcube_f32.ll"), "16", "16", "1", "--tex-flag"]),
        ):
            r = run_loader(args, self._compute_env({"NVMTL_AIR_COMPILER_TEX": "1"}))
            self.assertNotEqual(r.returncode, 0, fx_name)
            st, tel, _ = parse_compute_output(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "-6", (fx_name, st))
            self.assertEqual(tel["dlopen_ok"], "0", (fx_name, tel))
            self.assertEqual(tel["compile_failures"], "0", (fx_name, tel))

        for fx_name in ("phase13_gfx_ps_tex3d.ll", "phase13_gfx_ps_cube.ll"):
            r = run_loader(
                ["--compile-graphics", str(FIXTURES / fx_name), "fragment", "--allow-textures"],
                self._gfx_env(),
            )
            self.assertNotEqual(r.returncode, 0, fx_name)
            st, tel, _ = parse_gfx_output(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "-6", (fx_name, st))
            self.assertEqual(tel["dlopen_ok"], "0", (fx_name, tel))

    def test_phase15_fc_compute_and_graphics_roundtrip(self):
        fx = FIXTURES / "phase14_funcconst_fold.ll"

        # 1. Granular NVMTL_AIR_COMPILER_FC=1 with Metal typed FC values (Bool=53, Float=3).
        r_a = run_loader(
            ["--compile", str(fx), "16", "16", "1", "--dump-isa", "--fc-metal=0:53:1,1:3:2.5"],
            self._compute_env({"NVMTL_AIR_COMPILER_FC": "1"}),
        )
        self.assertEqual(r_a.returncode, 0, r_a.stdout + r_a.stderr)
        st_a, tel_a, isa_a = parse_compute_output(r_a.stdout)
        self.assertEqual(st_a["rc"], "0", st_a)
        self.assertEqual(st_a["layout_valid"], "1", st_a)
        self.assertEqual(st_a["ib_checks_ok"], "1", st_a)
        self.assertEqual(tel_a["hits"], "1", tel_a)
        self.assertTrue(isa_a and isa_a[-1] == 0xBFB00000)
        self.assertEqual(
            isa_a,
            run_phase1(fx, env_extra={"NULLARC_AIR_FC_SPEC": "func_scale=true;func_bias=2.5"}),
            "Phase 15 typed Metal FC ISA must match air_nir_phase1 bit-for-bit",
        )

        # 2. Distinct FC values under master switch PHASE15=1 produce distinct specialized ISA.
        r_b = run_loader(
            ["--compile", str(fx), "16", "16", "1", "--dump-isa", "--fc-metal=0:53:1,1:3:-1.5"],
            self._compute_env({"NVMTL_AIR_COMPILER_PHASE15": "1"}),
        )
        self.assertEqual(r_b.returncode, 0, r_b.stdout + r_b.stderr)
        _, _, isa_b = parse_compute_output(r_b.stdout)
        self.assertNotEqual(isa_a, isa_b, "different FC float values must produce distinct ISA")
        self.assertEqual(
            isa_b,
            run_phase1(fx, env_extra={"NULLARC_AIR_FC_SPEC": "func_scale=true;func_bias=-1.5"}),
        )

        # 3. Optional FC omitted folds differently (fewer instructions) and matches phase1.
        r_c = run_loader(
            ["--compile", str(fx), "16", "16", "1", "--dump-isa", "--fc-metal=0:53:1"],
            self._compute_env({"NVMTL_AIR_COMPILER_FC": "1"}),
        )
        self.assertEqual(r_c.returncode, 0, r_c.stdout + r_c.stderr)
        _, _, isa_c = parse_compute_output(r_c.stdout)
        self.assertNotEqual(isa_a, isa_c)
        self.assertEqual(isa_c, run_phase1(fx, env_extra={"NULLARC_AIR_FC_SPEC": "func_scale=true"}))

        # 4. Fail-closed FC error paths: missing required FC, unmapped index, type mismatch.
        for bad_args in (
            ["--compile", str(fx), "16", "16", "1"],
            ["--compile", str(fx), "16", "16", "1", "--fc-metal=99:53:1"],
            ["--compile", str(fx), "16", "16", "1", "--fc-metal=0:3:1.0"],
            ["--compile", str(fx), "16", "16", "1", "--fc-metal=0:58:1"],
        ):
            rb = run_loader(bad_args, self._compute_env({"NVMTL_AIR_COMPILER_PHASE15": "1"}))
            self.assertNotEqual(rb.returncode, 0, bad_args)
            stb, _, _ = parse_compute_output(rb.stdout + rb.stderr)
            self.assertEqual(stb["rc"], "-6", (bad_args, stb))

        # 5. Graphics PS with Function Constants through compile_graphics_ex.
        ps_fc = (
            "; SPDX-License-Identifier: MIT\n"
            'target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"\n'
            'target triple = "air64-apple-macosx15.0.0"\n'
            '@fc_gain.MTL_FC_INIT_0_f = internal addrspace(2) externally_initialized constant float undef, section "air.fc_initializer", align 4\n'
            "define <4 x float> @ps_fc_gain() {\n"
            "entry:\n"
            "  %g = load float, ptr addrspace(2) @fc_gain.MTL_FC_INIT_0_f, align 4\n"
            "  %v0 = insertelement <4 x float> undef, float %g, i64 0\n"
            "  %v1 = insertelement <4 x float> %v0, float %g, i64 1\n"
            "  %v2 = insertelement <4 x float> %v1, float %g, i64 2\n"
            "  %v3 = insertelement <4 x float> %v2, float 1.000000e+00, i64 3\n"
            "  ret <4 x float> %v3\n"
            "}\n"
            "!air.fragment = !{!0}\n"
            "!0 = !{ptr @ps_fc_gain, !1, !2}\n"
            "!1 = !{!3}\n"
            "!2 = !{}\n"
            '!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}\n'
            '!4 = !{ptr addrspace(2) @fc_gain.MTL_FC_INIT_0_f, !"float", !"gain", i32 0, i1 true}\n'
            "!air.function_constants = !{!4}\n"
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "ps_fc.ll"
            p.write_text(ps_fc, encoding="utf-8")
            rg1 = run_loader(
                ["--compile-graphics", str(p), "fragment", "--dump-isa", "--fc-metal=0:3:0.25"],
                self._gfx_env({"NVMTL_AIR_COMPILER_FC": "1"}),
            )
            self.assertEqual(rg1.returncode, 0, rg1.stdout + rg1.stderr)
            stg1, telg1, isag1 = parse_gfx_output(rg1.stdout)
            self.assertEqual(stg1["rc"], "0", stg1)
            self.assertEqual(telg1["graphics_hits"], "1", telg1)
            self.assertTrue(isag1 and isag1[-1] == 0xBFB00000)

            rg2 = run_loader(
                ["--compile-graphics", str(p), "fragment", "--dump-isa", "--fc-metal=0:3:0.75"],
                self._gfx_env({"NVMTL_AIR_COMPILER_PHASE15": "1"}),
            )
            self.assertEqual(rg2.returncode, 0, rg2.stdout + rg2.stderr)
            _, _, isag2 = parse_gfx_output(rg2.stdout)
            self.assertNotEqual(isag1, isag2, "different PS FC values must produce distinct GFX11 PS ISA")

    def test_phase15_argbuf_compute_and_graphics_roundtrip(self):
        fx = FIXTURES / "phase14_argbuf_bindless.ll"
        for env_flag in ({"NVMTL_AIR_COMPILER_ARGBUF": "1"}, {"NVMTL_AIR_COMPILER_PHASE15": "1"}):
            r = run_loader(["--compile", str(fx), "16", "16", "1", "--dump-isa"], self._compute_env(env_flag))
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            st, tel, isa = parse_compute_output(r.stdout)
            self.assertEqual(st["rc"], "0", st)
            self.assertEqual(st["layout_valid"], "1", st)
            self.assertEqual(st["has_argbuf"], "1", st)
            self.assertEqual(st["argbuf_mask"], "0x1", st)
            self.assertEqual(st["ib_checks_ok"], "1", st)
            self.assertEqual(tel["hits"], "1", tel)
            self.assertEqual(isa, run_phase1(fx))

        # Out-of-range argbuf binding index (location_index 40 >= 31) fails closed cleanly.
        bad_ab = read(fx).replace('!"air.location_index", i32 0,', '!"air.location_index", i32 40,', 1)
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "bad_argbuf.ll"
            p.write_text(bad_ab, encoding="utf-8")
            rb = run_loader(["--compile", str(p), "16", "16", "1"],
                            self._compute_env({"NVMTL_AIR_COMPILER_PHASE15": "1"}))
            self.assertNotEqual(rb.returncode, 0)
            stb, telb, _ = parse_compute_output(rb.stdout + rb.stderr)
            self.assertEqual(stb["rc"], "-6", stb)
            self.assertEqual(telb["compile_failures"], "0", telb)

    def test_phase15_tex3d_and_cube_compute_and_graphics_roundtrip(self):
        for fx_name in ("phase13_tex3d_f32.ll", "phase13_texcube_f32.ll"):
            fx = FIXTURES / fx_name
            for env_flag in ({"NVMTL_AIR_COMPILER_TEX3D": "1"}, {"NVMTL_AIR_COMPILER_PHASE15": "1"}):
                r = run_loader(
                    ["--compile", str(fx), "16", "16", "1", "--tex-flag", "--dump-isa"],
                    self._compute_env(env_flag),
                )
                self.assertEqual(r.returncode, 0, f"{fx_name}: {r.stdout}\n{r.stderr}")
                st, tel, isa = parse_compute_output(r.stdout)
                self.assertEqual(st["rc"], "0", st)
                self.assertEqual(st["layout_valid"], "1", st)
                self.assertEqual(st["has_textures"], "1", st)
                self.assertEqual(st["has_tex3d_or_cube"], "1", st)
                self.assertEqual(st["ib_checks_ok"], "1", st)
                self.assertEqual(tel["hits"], "1", tel)
                self.assertEqual(isa, run_phase1(fx, allow_textures=True))

        for fx_name in ("phase13_gfx_ps_tex3d.ll", "phase13_gfx_ps_cube.ll"):
            fx = FIXTURES / fx_name
            for env_flag in ({"NVMTL_AIR_COMPILER_TEX3D": "1"}, {"NVMTL_AIR_COMPILER_PHASE15": "1"}):
                r = run_loader(
                    ["--compile-graphics", str(fx), "fragment", "--allow-textures", "--dump-isa"],
                    self._gfx_env(env_flag),
                )
                self.assertEqual(r.returncode, 0, f"{fx_name}: {r.stdout}\n{r.stderr}")
                st, tel, isa = parse_gfx_output(r.stdout)
                self.assertEqual(st["rc"], "0", st)
                self.assertEqual(st["has_textures"], "1", st)
                self.assertEqual(tel["graphics_hits"], "1", tel)
                self.assertEqual(isa, run_phase1(fx, allow_textures=True, stage="fragment"))

    def test_phase15_unsupported_features_stay_fail_closed(self):
        # Unverified clip/layer/viewport outputs stay refused pre-dlopen even under PHASE15=1.
        fx_clip = FIXTURES / "phase14_gfx_vs_clip_layer.ll"
        r = run_loader(
            ["--compile-graphics", str(fx_clip), "vertex"],
            self._gfx_env({"NVMTL_AIR_COMPILER_PHASE15": "1"}),
        )
        self.assertNotEqual(r.returncode, 0)
        st, tel, _ = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "-6", st)
        self.assertEqual(tel["dlopen_ok"], "0", tel)


if __name__ == "__main__":
    unittest.main(verbosity=2)
