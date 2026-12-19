#!/usr/bin/env python3
"""Gate Stage 3 Phase 10: Opt-in 2D texture (T#+S#) runtime wiring & pure-buffer coverage sprint.

Always-on (no-Mesa) tests verify:
  * Additive NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES flag and NULLARC_AIR_NIR_SLOT_DESC_TABLE slot kind in
    src/nmplugin/nvmtl_air_nir_abi.h (preserving Compute ABI v1 binary compatibility);
  * Strict opt-in NVMTL_AIR_COMPILER_TEX=1 loader gate (default OFF fail-closed before dlopen; only exact "1"
    enables), plus Set-0 T#/S# descriptor-table validation and USER_DATA wiring in nvmtl_air_nir_loader.{h,c};
  * Dylib opts->flags validation accepts 0 or NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES and rejects unknown bits;
  * Phase 10 hand-written MIT synthetic fixtures (tex_copy_f32_buf.ll, tex_sample_f32_buf.ll,
    phase10_tex_gather_f32.ll, phase10_wide_emask_f32.ll) exist, carry SPDX-License-Identifier: MIT, and
    declare !air.kernel;
  * Strict RAW-text privacy audit across Phase 10 files (zero proprietary markers, user paths, or cache paths).

When MESA_DIR and MESA_BUILD are set, builds libnullarc_air_nir.dylib + air_nir_phase1 and verifies:
  * nm -gU exports ONLY the exact 6 ABI symbols (3 compute v1 + 3 graphics v2);
  * otool -L links ONLY the exact 3 system libraries (/usr/lib/{libc++.1,libSystem.B,libz.1}.dylib);
  * Default (NVMTL_AIR_COMPILER_TEX unset / 0) rejects tex_copy_f32_buf.ll and tex_sample_f32_buf.ll cleanly as
    unsupported_fallbacks (rc=-6, compile_failures=0) BEFORE dlopen;
  * Opt-in (NVMTL_AIR_COMPILER_TEX=1) compiles tex_copy_f32_buf.ll (T#) and tex_sample_f32_buf.ll (T#+S#)
    through nvmtl_air_nir_loader -> dlopen -> libnullarc_air_nir.dylib -> GFX11 Wave32 ISA with exact ISA
    parity against air_nir_phase1, valid Set-0 descriptor layout (user_sgpr=4, desc_sgpr=0x2, desc_bytes=32/64),
    valid PM4 IB checks, MIMG image_load / image_sample opcodes, and s_endpgm terminator;
  * phase10_tex_gather_f32.ll (tg4 + get_read_sampler) compiles cleanly with NVMTL_AIR_COMPILER_TEX=1 and
    fails closed when unset;
  * phase10_wide_emask_f32.ll (wide-vector air.convert, splat, agx3 edgecheck/emask/yield) compiles cleanly
    through the DEFAULT pure-buffer path (NVMTL_AIR_COMPILER_TEX unset).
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
LOADER_H = ROOT / "src/nmplugin/nvmtl_air_nir_loader.h"
LOADER_C = ROOT / "src/nmplugin/nvmtl_air_nir_loader.c"
PM4_C = ROOT / "src/nmplugin/nvmtl_pm4_compute.c"
NATIVE_C = ROOT / "src/nmplugin/nvmtl_native_compute.c"
DYLIB_C = POC_DIR / "air_nir_dylib.c"
DYLIB_BUILD = POC_DIR / "build_dylib.sh"
DYLIB = POC_DIR / "libnullarc_air_nir.dylib"
BUILD_SH = POC_DIR / "build.sh"
PHASE1_BIN = POC_DIR / "air_nir_phase1"
FRONTEND_C = POC_DIR / "air_nir_frontend.c"
LOADER_TEST_C = ROOT / "tests/test_air_nir_loader.c"
LOADER_BIN = ROOT / "build/tests/test_air_nir_loader"
DOC = ROOT / "docs/STAGE3-AIR-NIR-PHASE10-TEX-COV85.md"

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")

PHASE10_FIXTURES = [
    "tex_copy_f32_buf.ll",
    "tex_sample_f32_buf.ll",
    "phase10_tex_gather_f32.ll",
    "phase10_wide_emask_f32.ll",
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


class Phase10ContractTests(unittest.TestCase):
    def test_abi_additive_texture_flag_and_desc_slot(self):
        abi = read(ABI_H)
        self.assertIn("NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES", abi)
        self.assertIn("NULLARC_AIR_NIR_SLOT_DESC_TABLE", abi)
        self.assertIn("#define NULLARC_AIR_NIR_ABI_VERSION 1u", abi)

    def test_loader_opt_in_tex_gate(self):
        lh = read(LOADER_H)
        lc = read(LOADER_C)
        self.assertIn('NVMTL_AIR_NIR_ENV_TEX', lh)
        self.assertIn('"NVMTL_AIR_COMPILER_TEX"', lh)
        self.assertIn("nvmtl_air_nir_textures_selected", lh)
        self.assertIn("nvmtl_air_nir_textures_enabled", lh)
        self.assertIn("desc_table_va", lh)
        self.assertIn("NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES", lc)
        self.assertIn("NULLARC_AIR_NIR_SLOT_DESC_TABLE", lc)

    def test_dylib_flag_validation(self):
        dy = read(DYLIB_C)
        self.assertIn("NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES", dy)
        self.assertIn("opts->flags & ~NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES", dy)
        self.assertIn("NULLARC_AIR_NIR_SLOT_DESC_TABLE", dy)

    def test_frontend_phase10_lowerings_present(self):
        fe = read(FRONTEND_C)
        for needle in (
            "AIR_INTR_GATHER_TEXTURE_2D",
            "AIR_INTR_GET_READ_SAMPLER",
            "nir_texop_tg4",
            "llvm.agx3.edgecheck",
            "llvm.agx3.load.with.emask.",
            "llvm.agx3.store.with.emask.",
            "llvm.agx3.yield",
            "ssa_hash",
        ):
            self.assertIn(needle, fe, needle)

    def test_phase10_fixtures_exist_mit_and_well_formed(self):
        for name in PHASE10_FIXTURES:
            p = FIXTURES / name
            self.assertTrue(p.is_file(), f"missing fixture {p}")
            txt = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", txt, name)
            self.assertIn("!air.kernel = !{!0}", txt, name)

    def test_asan_ubsan_loader_unit_suite_passes(self):
        r = run_loader([])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("PASS", r.stdout)

    def test_raw_privacy_audit_phase10_files(self):
        audit = ROOT / ".github" / "scripts" / "privacy_audit.py"
        targets = [FIXTURES / n for n in PHASE10_FIXTURES]
        if DOC.is_file():
            targets.append(DOC)
        # Also verify no literal cache/user path tokens appear via constructed patterns so this test file
        # itself stays free of privacy-audit trigger strings.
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
class Phase10MesaIntegrationTests(unittest.TestCase):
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

    def test_tex_copy_and_sample_default_off_fail_closed(self):
        base_env = {
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_COMPILER": "nir",
            "NVMTL_AIR_NIR_DYLIB": str(DYLIB),
        }
        for name in ("tex_copy_f32_buf.ll", "tex_sample_f32_buf.ll", "phase10_tex_gather_f32.ll"):
            for tex_val in (None, "0"):
                env = dict(base_env)
                if tex_val is not None:
                    env["NVMTL_AIR_COMPILER_TEX"] = tex_val
                r = run_loader(["--compile", str(FIXTURES / name), "16", "16", "1", "--tex-flag"], env)
                self.assertNotEqual(r.returncode, 0, f"{name} must fail closed when TEX={tex_val}")
                st, tel, _ = parse_compute_output(r.stdout + r.stderr)
                self.assertEqual(st["rc"], "-6", f"{name}: {st}")
                self.assertEqual(tel["unsupported_fallbacks"], "1", f"{name}: {tel}")
                self.assertEqual(tel["compile_failures"], "0", f"{name}: {tel}")
                self.assertEqual(tel["dlopen_ok"], "0", f"{name} must not dlopen when TEX={tex_val}")

    def test_tex_copy_sample_gather_opt_in_wave32_and_isa_parity(self):
        env = {
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_COMPILER": "nir",
            "NVMTL_AIR_COMPILER_TEX": "1",
            "NVMTL_AIR_NIR_DYLIB": str(DYLIB),
        }
        cases = [
            ("tex_copy_f32_buf.ll", (16, 16, 1), 32, 1, 0, 0xF0000000),
            ("tex_sample_f32_buf.ll", (16, 16, 1), 64, 1, 1, 0xF07C0000),
            ("phase10_tex_gather_f32.ll", (16, 16, 1), 64, 1, 1, 0xF0C80000),
        ]
        for name, tg, want_desc_bytes, want_nt, want_ns, want_mimg_prefix in cases:
            with self.subTest(fixture=name):
                fx = FIXTURES / name
                r = run_loader(["--compile", str(fx), str(tg[0]), str(tg[1]), str(tg[2]),
                                "--tex-flag", "--dump-isa"], env)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                st, tel, isa = parse_compute_output(r.stdout + r.stderr)
                self.assertEqual(st["rc"], "0", st)
                self.assertEqual(st["layout_valid"], "1", st)
                self.assertEqual(st["layout_ok"], "1", st)
                self.assertEqual(st["ib_checks_ok"], "1", st)
                self.assertEqual(st["has_textures"], "1", st)
                self.assertEqual(st["n_textures"], str(want_nt), st)
                self.assertEqual(st["n_samplers"], str(want_ns), st)
                self.assertEqual(st["user_sgpr"], "4", st)
                self.assertEqual(st["desc_sgpr"], "0x2", st)
                self.assertEqual(st["desc_bytes"], str(want_desc_bytes), st)
                self.assertEqual(tel["hits"], "1", tel)
                self.assertEqual(tel["compile_failures"], "0", tel)
                # Confirm GFX11 s_endpgm and exact MIMG opcode class present.
                self.assertEqual(isa[-1], 0xBFB00000, f"{name} missing GFX11 s_endpgm")
                self.assertTrue(any((w & 0xFFFF0000) == want_mimg_prefix for w in isa),
                                f"{name} missing MIMG prefix 0x{want_mimg_prefix:08X}")
                # Exact dword-for-dword parity against air_nir_phase1 --allow-textures.
                p1_isa, _ = run_phase1_isa(fx, tg, allow_textures=True)
                self.assertEqual(isa, p1_isa, f"{name} ISA mismatch between loader and air_nir_phase1")

    def test_wide_emask_pure_buffer_default_path(self):
        env = {
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_COMPILER": "nir",
            "NVMTL_AIR_NIR_DYLIB": str(DYLIB),
        }
        fx = FIXTURES / "phase10_wide_emask_f32.ll"
        r = run_loader(["--compile", str(fx), "64", "1", "1", "--dump-isa"], env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_compute_output(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(st["has_textures"], "0", st)
        self.assertEqual(st["layout_valid"], "1", st)
        self.assertEqual(st["ib_checks_ok"], "1", st)
        self.assertEqual(tel["hits"], "1", tel)
        self.assertEqual(isa[-1], 0xBFB00000)
        p1_isa, _ = run_phase1_isa(fx, (64, 1, 1), allow_textures=False)
        self.assertEqual(isa, p1_isa)


if __name__ == "__main__":
    unittest.main(verbosity=2)
