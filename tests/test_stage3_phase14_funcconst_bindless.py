#!/usr/bin/env python3
"""Gate Stage 3 Phase 14: Function Constants specialization, Argument Buffer / bindless frontend lowering,
and the 85%+ graphics coverage sprint.

Always-on (no-Mesa) tests verify:
  * air_nir_frontend.c parses !air.function_constants metadata and air.fc_initializer globals, resolves typed
    specializations from NULLARC_AIR_FC_SPEC, folds constant-offset global loads and
    air.is_function_constant_defined, and fails closed on unspecialized required constants;
  * argument-buffer descriptor structs (air.indirect_buffer / air.struct_type_info / air.indirect_argument)
    are recognised recursively and reported via air_nir_metadata_summary in phase1 and scan output;
  * Phase 14 graphics coverage additions: VS clip_distance / render_target_array_index / viewport_array_index
    outputs, adjacent vertex attribute points, unused texture/sampler args (!"air.arg_unused"), fragment
    render_target framebuffer-fetch inputs, and PS render-target index resolution from constant globals;
  * frontend performance work (symbol hash, label hash, single-pass phi rewrite, single-pass const scan,
    scan metadata index) stays behavior-preserving while preserving MAX_LABELS 8192 and ABI invariants;
  * nvmtl_air_nir_loader.c rejects function constants when the explicit kill switch is set, argument buffers / bindless descriptors and
    unverified graphics outputs strictly fail-closed before dlopen in both compute and graphics paths,
    without over-blocking plain modules;
  * ABI/label/build invariants hold (MAX_LABELS 8192, 6 exported symbols, kKextBuild 36, ABI v1/v2);
  * Phase 14 hand-written MIT synthetic fixtures exist and are well formed;
  * Makefile Phase 14 targets exist, the phase14 dry-run skips cleanly without Mesa, and the new test
    is wired into the default test target;
  * ASan/UBSan C unit suites (test_air_nir_loader, test_native_compute_backend) pass;
  * Strict RAW-text privacy audit across Phase 14 files and the Phase 14 doc carries the required
    coverage, ceiling and fail-closed notes.

When MESA_DIR and MESA_BUILD are set, builds libnullarc_air_nir.dylib + air_nir_phase1 + air_nir_scan and
verifies:
  * nm -gU exports ONLY the exact 6 ABI symbols (3 compute v1 + 3 graphics v2);
  * otool -L links ONLY the exact 3 system libraries (/usr/lib/{libc++.1,libSystem.B,libz.1}.dylib);
  * the function-constant fixture requires specialization, folds differently for different
    NULLARC_AIR_FC_SPEC values, supports optional-unspecialized zero semantics, produces exact direct-dylib /
    phase1 ISA parity, and fails closed deterministically on bad or missing specs;
  * the argument-buffer fixture compiles offline with exact ISA parity and deterministic metadata counts,
    while the runtime compute loader rejects it pre-dlopen;
  * the VS clip/layer/viewport fixture compiles offline with exact ISA parity and NIR markers, while the
    runtime graphics loader rejects it pre-dlopen;
  * plain buffer / 2D-texture compute and solid-color fragment controls are not over-blocked.
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from nullarc_test_build import ensure_air_nir_loader_bin, ensure_native_compute_backend_bin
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
SCAN_C = POC_DIR / "air_nir_scan.c"
PHASE1_C = POC_DIR / "air_nir_phase1.c"
INTERNAL_H = POC_DIR / "air_nir_internal.h"
DYLIB_C = POC_DIR / "air_nir_dylib.c"
DYLIB = POC_DIR / "libnullarc_air_nir.dylib"
DYLIB_BUILD = POC_DIR / "build_dylib.sh"
BUILD_SH = POC_DIR / "build.sh"
PHASE1_BIN = POC_DIR / "air_nir_phase1"
SCAN_BIN = POC_DIR / "air_nir_scan"
LOADER_TEST_C = ROOT / "tests/test_air_nir_loader.c"
LOADER_BIN = ROOT / "build/tests/test_air_nir_loader"
NATIVE_TEST_C = ROOT / "tests/test_native_compute_backend.c"
NATIVE_TEST_BIN = ROOT / "build/tests/test_native_compute_backend"
PHX_TABLES_H = ROOT / "src/phxbringup/v2/PhxV2Tables.h"
DOC = ROOT / "docs/STAGE3-AIR-NIR-PHASE14-FUNCCONST-BINDLESS.md"
MAKEFILE = ROOT / "Makefile"

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")

PHASE14_FIXTURES = [
    "phase14_funcconst_fold.ll",
    "phase14_argbuf_bindless.ll",
    "phase14_gfx_vs_clip_layer.ll",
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
           if not k.startswith("NVMTL_") and not k.startswith("NULLARC_AIR_")
           and k not in ("AIR_NIR_DUMP_NIR", "AIR_SCAN_VERBOSE")}
    if extra:
        env.update(extra)
    return env


def ensure_loader_bin() -> Path:
    return ensure_air_nir_loader_bin(ROOT, env=clean_env())


def ensure_native_bin() -> Path:
    return ensure_native_compute_backend_bin(ROOT, env=clean_env())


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


def run_phase1(fixture: Path, tg=(16, 16, 1), allow_textures: bool = False, stage: str = "",
               extra_args=None, env_extra=None, dump_isa: bool = True):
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
    if extra_args:
        cmd.extend(extra_args)
    return subprocess.run(cmd, capture_output=True, text=True, cwd=str(ROOT),
                          env=clean_env(env_extra))


def phase1_isa(r) -> list:
    if r.returncode != 0:
        raise AssertionError(f"air_nir_phase1 failed: {r.stdout}\n{r.stderr}")
    isa_part = r.stdout.split("---- ISA")[1]
    if "G4 " in isa_part:
        isa_part = isa_part.split("G4 ")[0]
    return [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{8})", isa_part)]


def phase1_meta_line(stdout: str):
    for line in stdout.splitlines():
        if line.startswith("meta "):
            return line
    return ""


class Phase14ContractTests(unittest.TestCase):
    def test_frontend_compiler_and_scanner_phase14_features_present(self):
        fe = read(FRONTEND_C)
        comp = read(COMPILER_C)
        ih = read(INTERNAL_H)
        scan = read(SCAN_C)
        p1 = read(PHASE1_C)
        dylib = read(DYLIB_C)
        for needle in (
            "AIR_NIR_MAX_FC",
            "air_fc_meta",
            "read_function_constants",
            "fc_by_global",
            "fc_type_layout",
            "fc_parse_scalar_token",
            "fc_key_matches",
            "NULLARC_AIR_FC_SPEC",
            'strncmp(s, "!air.function_constants", 23)',
            "air.fc_initializer",
            "AIR_INTR_IS_FC_DEFINED",
            '"air.is_function_constant_defined"',
            "AIR_INTR_NORM_FC_PRED",
            "air.normalize_function_constant_predicate",
            "air_try_fold_const_global_load",
            "needs_fc_spec",
            "argbuf_scan_struct",
            "md_ref_after",
            '"air.indirect_argument"',
            '"air.struct_type_info"',
            '"air.indirect_buffer"',
            '"air.indirect_constant"',
            "resolve_global_int_const",
            "AIR_OUT_CLIP_DISTANCE",
            "AIR_OUT_LAYER",
            "AIR_OUT_VIEWPORT",
            '"air.clip_distance"',
            '"air.render_target_array_index"',
            '"air.viewport_array_index"',
            "AIR_ARG_TEXTURE_UNUSED",
            "AIR_ARG_FRAG_COLOR_IN",
            "is_arg_unused",
            "air_nir_metadata_summary",
            "AIR_SYM_HASH_BUCKETS",
            "sym_hash_insert",
            "label_hash_build",
            "const_used",
            "phi_rewrite_pred",
            "#define MAX_LABELS 8192",
            "#define AIR_LABEL_MAX 512",
        ):
            self.assertIn(needle, fe, needle)
        for needle in (
            "AIR_NIR_MAX_FC",
            "air_fc_meta",
            "AIR_OUT_CLIP_DISTANCE",
            "AIR_OUT_LAYER",
            "AIR_OUT_VIEWPORT",
            "AIR_ARG_TEXTURE_UNUSED",
            "AIR_ARG_FRAG_COLOR_IN",
            "is_argument_buffer",
            "num_tex_descriptors",
            "num_sampler_descriptors",
            "num_buffer_descriptors",
            "vs_clipdist_mask",
            "vs_clipdist_count",
            "has_layer",
            "has_viewport",
            "fc_declared",
            "fc_specialized",
            "fc_unspecialized_required",
            "fc_unspecialized_optional",
            "argbuf_args",
            "argbuf_tex_descriptors",
            "argbuf_sampler_descriptors",
            "argbuf_buffer_descriptors",
            "air_nir_metadata_summary",
        ):
            self.assertIn(needle, ih, needle)
        for needle in (
            "export_clipdist_mask",
            "skip_viewport_state_culling",
            "clip_distance_array_size",
        ):
            self.assertIn(needle, comp, needle)
        for needle in (
            "--fc-spec=",
            "metadata_fc",
            "metadata_argbuf",
            "md_index",
            "md_index_build",
            "seen_add",
            "meta_fc_unspec_required",
            "meta_argbuf_buffer",
        ):
            self.assertIn(needle, scan, needle)
        for needle in ("--fc-spec=", "air_nir_metadata_summary", 'printf("meta %-17s %s\\n"'):
            self.assertIn(needle, p1, needle)
        self.assertIn("air_nir_metadata_summary", dylib)

    def test_runtime_loader_phase14_guards_present(self):
        lc = read(LOADER_C)
        for needle in (
            "air_ll_mentions_function_constants",
            "air_ll_mentions_argument_buffer",
            "air_ll_mentions_unverified_gfx_outputs",
            'strstr(ll, "air.function_constant")',
            'strstr(ll, "air.fc_initializer")',
            'strstr(ll, "MTL_FC_INIT")',
            'strstr(ll, "air.indirect_argument")',
            'strstr(ll, "air.indirect_buffer")',
            'strstr(ll, "texture2d_wrapper")',
            'strstr(ll, "sampler_wrapper")',
            'strstr(ll, "air.clip_distance")',
            'strstr(ll, "air.render_target_array_index")',
            'strstr(ll, "air.viewport_array_index")',
            "AIR function constants are not supported at runtime (fail closed)",
            "AIR argument buffer / bindless descriptors are not supported at runtime (fail closed)",
            "AIR unverified graphics outputs are not supported at runtime (fail closed)",
            "AIR function constants graphics modules are not supported at runtime (fail closed)",
            "AIR argument buffer / bindless graphics descriptors are not supported at runtime (fail closed)",
            "AIR unverified graphics outputs (clip distance / array index) are not supported at runtime (fail closed)",
            "unsupported_fallbacks++",
            "graphics_unsupported_fallbacks++",
        ):
            self.assertIn(needle, lc, needle)

    def test_abi_and_label_invariants_preserved(self):
        fe = read(FRONTEND_C)
        abi = read(ABI_H)
        self.assertIn("#define MAX_LABELS 8192", fe)
        self.assertIn("#define AIR_LABEL_MAX 512", fe)
        self.assertIn("#define MAX_PHIS 2048", fe)
        self.assertIn("#define AIR_PHI_MAX_SOURCES 64", fe)
        self.assertRegex(abi, r"#define\s+NULLARC_AIR_NIR_ABI_VERSION\s+1u")
        self.assertRegex(abi, r"#define\s+NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION\s+2u")
        self.assertIn("spi_ps_input_cntl[NULLARC_AIR_NIR_GFX_MAX_PS_INPUT_CNTL]", abi)
        self.assertRegex(read(PHX_TABLES_H),
                         r"static\s+constexpr\s+uint32_t\s+kKextBuild\s*=\s*36\s*;")

    def test_phase14_fixtures_exist_mit_and_well_formed(self):
        for name in PHASE14_FIXTURES:
            p = FIXTURES / name
            self.assertTrue(p.is_file(), f"missing fixture {p}")
            txt = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", txt, name)
            self.assertIn('target triple = "air64-apple-macosx15.0.0"', txt, name)

        fc = read(FIXTURES / "phase14_funcconst_fold.ll")
        self.assertIn("!air.kernel = !{!0}", fc)
        self.assertIn("!air.function_constants = !{!6, !7}", fc)
        self.assertIn("@fc_scale.MTL_FC_INIT_0_b = internal addrspace(2)", fc)
        self.assertIn('section "air.fc_initializer"', fc)
        self.assertIn("air.is_function_constant_defined", fc)
        self.assertIn("air.normalize_function_constant_predicate", fc)
        self.assertIn('!"bool", !"func_scale", i32 0, i1 true', fc)
        self.assertIn('!"float", !"func_bias", i32 1, i1 false', fc)

        ab = read(FIXTURES / "phase14_argbuf_bindless.ll")
        self.assertIn("!air.kernel = !{!0}", ab)
        self.assertIn('!"air.indirect_buffer"', ab)
        self.assertIn('!"air.struct_type_info", !6', ab)
        self.assertIn('!"air.indirect_argument"', ab)
        self.assertIn('!"air.indirect_constant"', ab)
        self.assertIn('!"air.texture"', ab)
        self.assertIn('!"air.sampler"', ab)
        self.assertIn('!"air.buffer"', ab)
        self.assertIn("%struct.texture2d_wrapper", ab)
        self.assertIn("%struct.sampler_wrapper", ab)

        vs = read(FIXTURES / "phase14_gfx_vs_clip_layer.ll")
        self.assertIn("!air.vertex = !{!0}", vs)
        self.assertIn('!"air.position"', vs)
        self.assertIn('!"air.clip_distance"', vs)
        self.assertIn('!"air.render_target_array_index"', vs)
        self.assertIn('!"air.viewport_array_index"', vs)

    def test_asan_ubsan_c_unit_suites_pass(self):
        r = subprocess.run([str(ensure_loader_bin())], capture_output=True, text=True,
                           cwd=str(ROOT), env=clean_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("PASS", r.stdout)
        self.assertIn("no dlopen on default path", r.stdout)
        ltc = read(LOADER_TEST_C)
        for needle in (
            "test_phase14_funcconst_argbuf_gate_before_dlopen",
            "test_graphics_phase14_gate_before_dlopen",
            "direct_dylib_main",
            "--direct-dylib",
        ):
            self.assertIn(needle, ltc, needle)

        r2 = subprocess.run([str(ensure_native_bin())], capture_output=True, text=True,
                            cwd=str(ROOT), env=clean_env())
        self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
        self.assertIn("OK", r2.stdout)

    def test_makefile_phase14_targets_and_dry_run_skip(self):
        mk = read(MAKEFILE)
        self.assertIn("check-stage3-air-nir-phase14:", mk)
        self.assertIn("test-stage3-phase14:", mk)
        self.assertIn("stage3-air-nir-phase14-dry-run:", mk)
        self.assertGreaterEqual(mk.count("tests/test_stage3_phase14_funcconst_bindless.py"), 2)
        start = mk.index("stage3-air-nir-phase14-dry-run:")
        block = mk[start:start + 1000]
        self.assertIn("skipping", block)
        self.assertNotIn("--live", block)
        r = subprocess.run(["make", "stage3-air-nir-phase14-dry-run", "MESA_DIR=", "MESA_BUILD="],
                           capture_output=True, text=True, cwd=str(ROOT))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("skipping", r.stdout + r.stderr)

    def test_phase14_doc_and_raw_privacy_audit(self):
        audit = ROOT / ".github" / "scripts" / "privacy_audit.py"
        targets = [FIXTURES / n for n in PHASE14_FIXTURES]
        targets += [FRONTEND_C, COMPILER_C, SCAN_C, PHASE1_C, INTERNAL_H, LOADER_C,
                    LOADER_TEST_C, Path(__file__)]
        if DOC.is_file():
            targets.append(DOC)
            doc = read(DOC)
            for needle in (
                "Phase 14", "Function Constants", "Argument Buffer", "bindless",
                "Release", "Debug", "MAX_LABELS 8192", "6 exported symbols",
                "strictly offline", "tessellation", "imageblock", "fail-closed", "0 crashes",
                "NULLARC_AIR_FC_SPEC", "metadata_fc", "metadata_argbuf",
                "95/113", "744", "895/900", "air.patch",
            ):
                self.assertIn(needle, doc, needle)
        else:
            self.fail(f"missing Phase 14 doc {DOC}")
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
class Phase14MesaIntegrationTests(unittest.TestCase):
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

    def _direct_env(self, fc_spec=None):
        env = {"NVMTL_AIR_NIR_DYLIB": str(DYLIB)}
        if fc_spec is not None:
            env["NULLARC_AIR_FC_SPEC"] = fc_spec
        return env

    def _compute_loader_env(self, fc_spec=None):
        env = {
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_COMPILER": "nir",
            "NVMTL_AIR_COMPILER_TEX": "1",
            "NVMTL_AIR_NIR_DYLIB": str(DYLIB),
        }
        if fc_spec is not None:
            env["NULLARC_AIR_FC_SPEC"] = fc_spec
        return env

    def _compute_loader_env_fc_disabled(self, fc_spec=None):
        env = self._compute_loader_env(fc_spec)
        env["NVMTL_AIR_COMPILER_FC"] = "0"
        return env

    def _gfx_env(self):
        return {
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_GRAPHICS_COMPILER": "nir",
            "NVMTL_AIR_NIR_DYLIB": str(DYLIB),
        }

    def _gfx_env_fc_disabled(self):
        return dict(self._gfx_env(), NVMTL_AIR_COMPILER_FC="0")

    def test_phase14_funcconst_specialization_fold_and_runtime_gate(self):
        fx = FIXTURES / "phase14_funcconst_fold.ll"

        # Unspecialized required constant fails closed deterministically, direct and via phase1.
        r = run_loader(["--direct-dylib", str(fx), "compute", "--dump-isa"], self._direct_env())
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        st, isa = parse_direct_output(r.stdout)
        self.assertEqual(st["rc"], "-3", st)
        self.assertIn("required but not specialized", st.get("diag", ""), st)
        self.assertIn("NULLARC_AIR_FC_SPEC", st.get("diag", ""), st)
        self.assertIsNone(isa)

        r = run_phase1(fx)
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("required but not specialized", r.stdout + r.stderr)

        # Spec A: both specialized (required bool true + optional float 2.5).
        spec_a = "func_scale=true;func_bias=2.5"
        r = run_loader(["--direct-dylib", str(fx), "compute", "--dump-isa"],
                       self._direct_env(spec_a))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st_a, isa_a = parse_direct_output(r.stdout)
        self.assertEqual(st_a["rc"], "0", st_a)
        self.assertEqual(st_a["instructions"], "33", st_a)
        self.assertTrue(isa_a and isa_a[-1] == 0xBFB00000)

        rp = run_phase1(fx, env_extra={"NULLARC_AIR_FC_SPEC": spec_a})
        self.assertEqual(rp.returncode, 0, rp.stdout + rp.stderr)
        isa_p = phase1_isa(rp)
        self.assertEqual(isa_a, isa_p, "FC spec A direct-dylib/phase1 ISA mismatch")
        meta = phase1_meta_line(rp.stdout)
        for needle in ("fc_declared=2", "fc_specialized=2", "fc_required=1", "fc_optional=1",
                       "fc_unspecialized_required=0", "fc_unspecialized_optional=0",
                       "argbuf_args=0", "argbuf_tex=0", "argbuf_sampler=0", "argbuf_buffer=0"):
            self.assertIn(needle, meta, meta)

        # Spec B: only required specialized, optional unspecialized folds to false/zero (fewer instructions).
        spec_b = "func_scale=true"
        rb = run_phase1(fx, env_extra={"NULLARC_AIR_FC_SPEC": spec_b})
        self.assertEqual(rb.returncode, 0, rb.stdout + rb.stderr)
        isa_b = phase1_isa(rb)
        self.assertNotEqual(isa_a, isa_b, "optional unspecialized constant must fold differently")
        r = run_loader(["--direct-dylib", str(fx), "compute", "--dump-isa"],
                       self._direct_env(spec_b))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st_b, isa_b_direct = parse_direct_output(r.stdout)
        self.assertEqual(st_b["instructions"], "31", st_b)
        self.assertEqual(isa_b_direct, isa_b, "FC spec B direct-dylib/phase1 ISA mismatch")
        meta_b = phase1_meta_line(rb.stdout)
        for needle in ("fc_specialized=1", "fc_unspecialized_required=0",
                       "fc_unspecialized_optional=1"):
            self.assertIn(needle, meta_b, meta_b)

        # Spec C via --fc-spec: global-name key and different bias value gives different ISA, exact parity.
        spec_c = "@fc_scale.MTL_FC_INIT_0_b=1;func_bias=-1.5"
        rc = run_phase1(fx, extra_args=[f"--fc-spec={spec_c}"])
        self.assertEqual(rc.returncode, 0, rc.stdout + rc.stderr)
        isa_c = phase1_isa(rc)
        self.assertNotEqual(isa_a, isa_c, "--fc-spec must change the specialized ISA")
        r = run_loader(["--direct-dylib", str(fx), "compute", "--dump-isa"],
                       self._direct_env(spec_c))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st_c, isa_c_direct = parse_direct_output(r.stdout)
        self.assertEqual(st_c["instructions"], "33", st_c)
        self.assertEqual(isa_c_direct, isa_c, "FC spec C direct-dylib/phase1 ISA mismatch")

        # Unknown specialization key fails deterministically at parse time.
        rbogus = run_phase1(fx, env_extra={"NULLARC_AIR_FC_SPEC": "bogus=1"})
        self.assertNotEqual(rbogus.returncode, 0, rbogus.stdout + rbogus.stderr)
        self.assertIn("does not match any declared function constant", rbogus.stdout + rbogus.stderr)

        # FC is default-on after Wave 18C. Verify the specialized path, then test the explicit kill switch.
        r = run_loader(["--compile", str(fx), "16", "16", "1", "--tex-flag"],
                       self._compute_loader_env(fc_spec=spec_a))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        specialized, specialized_tel, _ = parse_compute_output(r.stdout)
        self.assertEqual(specialized["rc"], "0", specialized)
        self.assertEqual(specialized_tel["dlopen_ok"], "1", specialized_tel)
        self.assertEqual(specialized_tel["compile_failures"], "0", specialized_tel)

        r = run_loader(["--compile", str(fx), "16", "16", "1", "--tex-flag"],
                       self._compute_loader_env_fc_disabled(fc_spec=spec_a))
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        st2, tel, _ = parse_compute_output(r.stdout + r.stderr)
        self.assertEqual(st2["rc"], "-6", st2)
        self.assertIn("AIR function constants are not supported at runtime (fail closed)",
                      st2.get("diag", ""), st2)
        self.assertEqual(tel["attempts"], "1", tel)
        self.assertEqual(tel["hits"], "0", tel)
        self.assertEqual(tel["fallbacks"], "1", tel)
        self.assertEqual(tel["unsupported_fallbacks"], "1", tel)
        self.assertEqual(tel["compile_failures"], "0", tel)
        self.assertEqual(tel["dlopen_ok"], "0", tel)
        self.assertEqual(tel["dlopen_failures"], "0", tel)

    def test_phase14_argbuf_offline_metadata_and_runtime_gate(self):
        fx = FIXTURES / "phase14_argbuf_bindless.ll"
        r = run_loader(["--direct-dylib", str(fx), "compute", "--dump-isa"], self._direct_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, isa = parse_direct_output(r.stdout)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(st["instructions"], "19", st)
        self.assertTrue(isa and isa[-1] == 0xBFB00000)

        rp = run_phase1(fx)
        self.assertEqual(rp.returncode, 0, rp.stdout + rp.stderr)
        self.assertEqual(isa, phase1_isa(rp), "argbuf direct-dylib/phase1 ISA mismatch")
        meta = phase1_meta_line(rp.stdout)
        for needle in ("argbuf_args=1", "argbuf_tex=1", "argbuf_sampler=1", "argbuf_buffer=2",
                       "fc_declared=0"):
            self.assertIn(needle, meta, meta)

        r = run_loader(["--compile", str(fx), "16", "16", "1", "--tex-flag"],
                       self._compute_loader_env())
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        st2, tel, _ = parse_compute_output(r.stdout + r.stderr)
        self.assertEqual(st2["rc"], "-6", st2)
        self.assertIn("AIR argument buffer / bindless descriptors are not supported at runtime (fail closed)",
                      st2.get("diag", ""), st2)
        self.assertEqual(tel["attempts"], "1", tel)
        self.assertEqual(tel["hits"], "0", tel)
        self.assertEqual(tel["unsupported_fallbacks"], "1", tel)
        self.assertEqual(tel["compile_failures"], "0", tel)
        self.assertEqual(tel["dlopen_ok"], "0", tel)

    def test_phase14_scan_metadata_summary_and_fc_spec(self):
        with tempfile.TemporaryDirectory() as td:
            for name in ("phase14_funcconst_fold.ll", "phase14_argbuf_bindless.ll"):
                (Path(td) / name).write_text(read(FIXTURES / name), encoding="utf-8")
            r = subprocess.run([
                str(SCAN_BIN), f"--dir={td}", "--allow-textures",
                "--fc-spec=func_scale=true;func_bias=1.25", "--timeout=5", "--limit=10", "--top=10",
            ], capture_output=True, text=True, cwd=str(ROOT), env=clean_env())
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("attempted            2", r.stdout)
            self.assertIn("pass_g2_aco_zero_diag 2", r.stdout)
            self.assertIn("crashes              0", r.stdout)
            self.assertIn(
                "metadata_fc          declared=2 specialized=2 required=1 optional=1 "
                "unspec_required=0 unspec_optional=0", r.stdout)
            self.assertIn(
                "metadata_argbuf      args=1 tex=1 sampler=1 buffer=2", r.stdout)

    def test_phase14_gfx_vs_clip_layer_offline_and_runtime_gate(self):
        fx = FIXTURES / "phase14_gfx_vs_clip_layer.ll"
        r = run_loader(["--direct-dylib", str(fx), "vertex", "--dump-isa"], self._direct_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, isa = parse_direct_output(r.stdout)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(st["reason"], "0", st)
        self.assertEqual(st["instructions"], "501", st)
        self.assertEqual(st["num_inputs"], "2", st)
        self.assertEqual(st["num_outputs"], "5", st)
        self.assertTrue(isa and isa[-1] == 0xBFB00000)

        rp = run_phase1(fx, stage="vertex")
        self.assertEqual(rp.returncode, 0, rp.stdout + rp.stderr)
        self.assertEqual(isa, phase1_isa(rp), "VS clip/layer direct-dylib/phase1 ISA mismatch")

        rn = run_phase1(fx, stage="vertex", env_extra={"AIR_NIR_DUMP_NIR": "1"}, dump_isa=False)
        self.assertEqual(rn.returncode, 0, rn.stdout + rn.stderr)
        for mark in ("clip_distance_array_size: 4", "@export_amd", "@store_buffer_amd"):
            self.assertIn(mark, rn.stdout, f"VS NIR dump missing {mark!r}")

        r = run_loader(["--compile-graphics", str(fx), "vertex"], self._gfx_env())
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        stg, tel, _ = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(stg["rc"], "-6", stg)
        self.assertEqual(stg["reason_name"], "unsupported_feature", stg)
        self.assertIn(
            "AIR unverified graphics outputs (clip distance / array index) are not supported at runtime (fail closed)",
            stg.get("diag", ""), stg)
        self.assertEqual(tel["graphics_attempts"], "1", tel)
        self.assertEqual(tel["graphics_hits"], "0", tel)
        self.assertEqual(tel["graphics_unsupported_fallbacks"], "1", tel)
        self.assertEqual(tel["graphics_compile_failures"], "0", tel)
        self.assertEqual(tel["dlopen_ok"], "0", tel)

    def test_phase14_runtime_guard_probes_and_controls(self):
        base = (
            "; SPDX-License-Identifier: MIT\n"
            "; synthetic Phase 14 runtime guard probe\n"
            "target triple = \"air64-apple-macosx15.0.0\"\n"
            "define void @probe() {\n"
            "entry:\n"
            "  ret void\n"
            "}\n"
        )
        with tempfile.TemporaryDirectory() as td:
            fc_file = Path(td) / "fc_gfx.ll"
            fc_file.write_text("; !air.function_constants = !{}\n" + base, encoding="utf-8")
            r = run_loader(["--compile-graphics", str(fc_file), "fragment"], self._gfx_env_fc_disabled())
            self.assertNotEqual(r.returncode, 0)
            st, tel, _ = parse_gfx_output(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "-6", st)
            self.assertEqual(st["reason_name"], "unsupported_feature", st)
            self.assertIn("AIR function constants graphics modules are not supported at runtime (fail closed)",
                          st.get("diag", ""), st)
            self.assertEqual(tel["graphics_unsupported_fallbacks"], "1", tel)
            self.assertEqual(tel["graphics_compile_failures"], "0", tel)
            self.assertEqual(tel["dlopen_ok"], "0", tel)

            # With the documented default-on FC contract, the guard is passed and missing stage metadata
            # is classified explicitly as no_entry by the compiler.
            r = run_loader(["--compile-graphics", str(fc_file), "fragment"], self._gfx_env())
            self.assertNotEqual(r.returncode, 0)
            st, tel, _ = parse_gfx_output(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "-5", st)
            self.assertEqual(st["reason_name"], "no_entry", st)
            self.assertIn("no !air.fragment metadata", st.get("diag", ""), st)
            self.assertEqual(tel["graphics_compile_failures"], "1", tel)
            self.assertEqual(tel["graphics_unsupported_fallbacks"], "0", tel)
            self.assertEqual(tel["dlopen_ok"], "1", tel)

            ab_file = Path(td) / "argbuf_gfx.ll"
            ab_file.write_text("; !\"air.indirect_argument\"\n" + base, encoding="utf-8")
            r = run_loader(["--compile-graphics", str(ab_file), "fragment"], self._gfx_env())
            self.assertNotEqual(r.returncode, 0)
            st, tel, _ = parse_gfx_output(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "-6", st)
            self.assertEqual(st["reason_name"], "unsupported_feature", st)
            self.assertIn(
                "AIR argument buffer / bindless graphics descriptors are not supported at runtime (fail closed)",
                st.get("diag", ""), st)
            self.assertEqual(tel["graphics_unsupported_fallbacks"], "1", tel)
            self.assertEqual(tel["graphics_compile_failures"], "0", tel)
            self.assertEqual(tel["dlopen_ok"], "0", tel)

        # Plain controls must not be over-blocked by the Phase 14 pre-dlopen guards.
        r = run_loader(["--compile", str(FIXTURES / "vecadd.ll"), "16", "16", "1"],
                       self._compute_loader_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, _ = parse_compute_output(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(tel["hits"], "1", tel)
        self.assertEqual(tel["dlopen_ok"], "1", tel)
        self.assertEqual(tel["unsupported_fallbacks"], "0", tel)

        r = run_loader(["--compile", str(FIXTURES / "tex_sample_2d_f32.ll"), "16", "16", "1", "--tex-flag"],
                       self._compute_loader_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, _ = parse_compute_output(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(tel["hits"], "1", tel)
        self.assertEqual(tel["dlopen_ok"], "1", tel)
        self.assertEqual(tel["unsupported_fallbacks"], "0", tel)

        r = run_loader(["--compile-graphics", str(FIXTURES / "gfx_ps_solid_color.ll"), "fragment"],
                       self._gfx_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        stg, tel, _ = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(stg["rc"], "0", stg)
        self.assertEqual(stg["reason"], "0", stg)
        self.assertEqual(tel["graphics_hits"], "1", tel)
        self.assertEqual(tel["dlopen_ok"], "1", tel)
        self.assertEqual(tel["graphics_unsupported_fallbacks"], "0", tel)


if __name__ == "__main__":
    unittest.main(verbosity=2)
