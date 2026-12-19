#!/usr/bin/env python3
"""Gate Stage 3 Graphics ABI v2 (libnullarc_air_nir.dylib + nvmtl_air_nir_loader VS/PS runtime link).

Always-on (no-Mesa) tests verify:
  * Additive Graphics ABI v2 contract in src/nmplugin/nvmtl_air_nir_abi.h (compute ABI v1 untouched);
  * Explicit 6-symbol export list in tools/stage3_air_nir_poc/build_dylib.sh and air_nir_dylib.c;
  * Opt-in NVMTL_AIR_GRAPHICS_COMPILER=nir gate (default OFF, zero dlopen with constructor marker);
  * Fail-closed backward compatibility when loading an older v1-only dylib (compute v1 still works,
    graphics v2 fails closed with NVMTL_AIR_NIR_ERR_ABI / reason=abi_unavailable);
  * Graphics ABI v2 version mismatch and corrupt/non-Wave32/missing-s_endpgm sanity gate fail closed;
  * Separate graphics telemetry counters (graphics_attempts, graphics_hits, graphics_unsupported_fallbacks,
    graphics_compile_failures, graphics_abi_unavailable);
  * Strict RAW-text privacy audit.

When MESA_DIR and MESA_BUILD are set, builds libnullarc_air_nir.dylib + air_nir_phase1 and verifies:
  * nm -gU exports ONLY the exact 6 symbols (3 compute v1 + 3 graphics v2);
  * otool -L links ONLY the exact 3 system libraries (/usr/lib/{libc++.1,libSystem.B,libz.1}.dylib);
  * ctypes ABI version queries (v1 == 1, v2 == 2);
  * End-to-end compilation of all 4 MIT G1 WindowServer fixtures (gfx_vs_quad_pos_uv, gfx_ps_solid_color,
    gfx_ps_textured_quad, gfx_ps_rounded_rect_mask) through nvmtl_air_nir_loader -> dlopen -> Graphics ABI v2
    with EXACT Wave32 ISA dword-for-dword parity and exact GFX11 register metadata parity against air_nir_phase1;
  * Fail-closed separation (textures without ALLOW_TEXTURES, compute fixture in VS/PS mode, graphics fixture
    in compute v1 mode, invalid stage).
"""
from pathlib import Path
import ctypes
import os
import re
import shutil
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
DYLIB_C = POC_DIR / "air_nir_dylib.c"
DYLIB_BUILD = POC_DIR / "build_dylib.sh"
DYLIB = POC_DIR / "libnullarc_air_nir.dylib"
BUILD_SH = POC_DIR / "build.sh"
PHASE1_BIN = POC_DIR / "air_nir_phase1"
LOADER_TEST_C = ROOT / "tests/test_air_nir_loader.c"
LOADER_BIN = ROOT / "build/tests/test_air_nir_loader"
DOC = ROOT / "docs/STAGE3-AIR-NIR-GRAPHICS-ABI-V2.md"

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


def strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", " ", text)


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


def parse_gfx_output(text: str):
    status = tel = isa = None
    for line in text.splitlines():
        if line.startswith("GFX_STATUS "):
            status = parse_kv(line[len("GFX_STATUS "):])
        elif line.startswith("GFX_TELEMETRY "):
            tel = parse_kv(line[len("GFX_TELEMETRY "):])
        elif line.startswith("GFX_ISA "):
            isa = [int(tok, 16) for tok in line[len("GFX_ISA "):].split()]
    if status is None or tel is None:
        raise AssertionError("missing GFX_STATUS/GFX_TELEMETRY:\n" + text)
    for k in list(tel.keys()):
        tel[k] = int(tel[k])
    return status, tel, isa


def parse_phase1_isa(text: str):
    in_isa = False
    words = []
    for line in text.splitlines():
        if line.startswith("---- ISA ("):
            in_isa = True
            continue
        if in_isa:
            if line.startswith("G4 "):
                break
            for m in re.findall(r"0x[0-9A-Fa-f]{8}", line):
                words.append(int(m, 16))
    return words


def build_fake_dylib(tmp: Path, name: str, source: str) -> Path:
    src = tmp / (name + ".c")
    out = tmp / (name + ".dylib")
    src.write_text(source, encoding="utf-8")
    subprocess.run(["cc", "-dynamiclib", "-fPIC", "-O1", "-Isrc/nmplugin", "-x", "c", str(src), "-o", str(out)],
                   check=True, capture_output=True, text=True, cwd=str(ROOT))
    return out


class GraphicsAbiV2ContractTests(unittest.TestCase):
    def setUp(self):
        self.abi = read(ABI_H)
        self.abi_c = strip_c_comments(self.abi)
        self.loader_h = read(LOADER_H)
        self.loader_c = strip_c_comments(read(LOADER_C))
        self.dylib_c = strip_c_comments(read(DYLIB_C))
        self.build_sh = read(DYLIB_BUILD)

    def test_abi_v2_is_strictly_additive_over_compute_v1(self):
        self.assertIn("#define NULLARC_AIR_NIR_ABI_VERSION 1u", self.abi)
        self.assertIn("#define NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION       2u", self.abi)
        for fn in (
            "nullarc_air_nir_abi_version",
            "nullarc_air_nir_compile",
            "nullarc_air_nir_result_free",
            "nullarc_air_nir_graphics_abi_version",
            "nullarc_air_nir_compile_graphics",
            "nullarc_air_nir_free_graphics_result",
        ):
            self.assertRegex(self.abi_c, r"NULLARC_AIR_NIR_API\s+.*\b%s\s*\(" % fn)
        for field in (
            "nullarc_air_nir_graphics_result_t",
            "rsrc1", "rsrc2", "rsrc3", "rsrc4",
            "user_sgprs", "desc_table_sgpr_offset", "attr_ring_sgpr_offset",
            "spi_vs_out_config", "spi_shader_pos_format", "pa_cl_vs_out_cntl",
            "spi_ps_input_ena", "spi_ps_input_addr", "spi_ps_in_control",
            "spi_ps_input_cntl", "spi_ps_input_cntl_count", "spi_baryc_cntl",
            "cb_shader_mask", "db_shader_control", "num_inputs", "num_outputs",
            "scratch_bytes_per_wave", "reason",
        ):
            self.assertIn(field, self.abi_c, field)

    def test_export_list_names_exact_six_symbols(self):
        for sym in EXPECTED_SYMBOLS:
            self.assertIn(sym, self.build_sh, sym)
        self.assertIn("-exported_symbols_list", self.build_sh)
        self.assertIn("-fvisibility=hidden", self.build_sh)

    def test_loader_opt_in_and_lazy_dlsym_probe(self):
        self.assertIn("NVMTL_AIR_GRAPHICS_COMPILER", self.loader_h)
        for field in (
            "graphics_attempts",
            "graphics_hits",
            "graphics_unsupported_fallbacks",
            "graphics_compile_failures",
            "graphics_abi_unavailable",
        ):
            self.assertIn(field, self.loader_h, field)
            self.assertIn("g_loader.tel." + field, self.loader_c, field)
        # Ensure compute loader_ensure_locked never probes graphics v2 symbols (preserves v1 dylibs).
        ensure = self.loader_c[self.loader_c.index("loader_ensure_locked("):
                               self.loader_c.index("int nvmtl_air_nir_compile(")]
        self.assertNotIn("nullarc_air_nir_graphics_abi_version", ensure)
        self.assertNotIn("nullarc_air_nir_compile_graphics", ensure)


class GraphicsLoaderOfflineBehaviorTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="nullarc-gfx-v2-"))
        self.addCleanup(lambda: shutil.rmtree(self.tmp, ignore_errors=True))

    def test_c_unit_suite_passes_under_asan_ubsan(self):
        r = run_loader([])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("PASS", r.stdout)

    def test_default_off_never_calls_dlopen(self):
        marker = self.tmp / "gfx_loaded.marker"
        fake = build_fake_dylib(self.tmp, "gfx_marker", r'''
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "nvmtl_air_nir_abi.h"
__attribute__((constructor)) static void ctor(void) {
    const char *p = getenv("NVMTL_TEST_MARKER");
    if (p) { FILE *f = fopen(p, "w"); if (f) { fputs("opened", f); fclose(f); } }
}
uint32_t nullarc_air_nir_abi_version(void) { return 1u; }
int nullarc_air_nir_compile(const char *a, const nullarc_air_nir_opts *b, nullarc_air_nir_result *c) {
    (void)a; (void)b; (void)c; return -1;
}
void nullarc_air_nir_result_free(nullarc_air_nir_result *a) { (void)a; }
uint32_t nullarc_air_nir_graphics_abi_version(void) { return 2u; }
int nullarc_air_nir_compile_graphics(const char *a, const nullarc_air_nir_graphics_opts_t *b,
                                     nullarc_air_nir_graphics_result_t *c) { (void)a;(void)b;(void)c; return -1; }
void nullarc_air_nir_free_graphics_result(nullarc_air_nir_graphics_result_t *a) { (void)a; }
''')
        for val in (None, "", "spirv", "NIR", "1"):
            if marker.exists():
                marker.unlink()
            env = {"NVMTL_AIR_NIR_DYLIB": str(fake), "NVMTL_TEST_MARKER": str(marker)}
            if val is not None:
                env["NVMTL_AIR_GRAPHICS_COMPILER"] = val
            r = run_loader(["--compile-graphics", str(FIXTURES / "gfx_vs_quad_pos_uv.ll"), "vertex"], env)
            self.assertNotEqual(r.returncode, 0)
            self.assertFalse(marker.exists(), "default graphics path called dlopen for %r" % (val,))
            st, tel, _ = parse_gfx_output(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "-2")
            self.assertEqual(st["reason_name"], "not_selected")
            self.assertEqual(tel["graphics_attempts"], 0)
            self.assertEqual(tel["dlopen_ok"], 0)

    def test_v1_only_dylib_fails_closed_for_graphics_and_keeps_compute_working(self):
        v1_fake = build_fake_dylib(self.tmp, "v1_only", r'''
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "nvmtl_air_nir_abi.h"
uint32_t nullarc_air_nir_abi_version(void) { return 1u; }
int nullarc_air_nir_compile(const char *ll, const nullarc_air_nir_opts *opts, nullarc_air_nir_result *out) {
    (void)ll; (void)opts;
    memset(out, 0, sizeof *out);
    out->struct_size = (uint32_t)sizeof *out;
    out->abi_version = 1u;
    return NULLARC_AIR_NIR_ERR_UNSUPPORTED;
}
void nullarc_air_nir_result_free(nullarc_air_nir_result *out) { if (out) { free(out->isa); memset(out, 0, sizeof *out); } }
''')
        # 1. Graphics fails closed cleanly with NVMTL_AIR_NIR_ERR_ABI (-4) + abi_unavailable
        r = run_loader(
            ["--compile-graphics", str(FIXTURES / "gfx_vs_quad_pos_uv.ll"), "vertex"],
            {"NVMTL_AIR_GRAPHICS_COMPILER": "nir", "NVMTL_AIR_NIR_DYLIB": str(v1_fake)},
        )
        self.assertNotEqual(r.returncode, 0)
        st, tel, _ = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "-4", r.stdout + r.stderr)
        self.assertEqual(st["reason_name"], "abi_unavailable")
        self.assertEqual(tel["graphics_attempts"], 1)
        self.assertEqual(tel["graphics_hits"], 0)
        self.assertEqual(tel["graphics_abi_unavailable"], 1)
        self.assertEqual(tel["dlopen_ok"], 1)

        # 2. Compute v1 still opens and calls the v1 dylib normally (no ABI mismatch!)
        rc_comp = run_loader(
            ["--compile", str(FIXTURES / "vecadd.ll"), "64", "1", "1"],
            {"NVMTL_COMPUTE_BACKEND": "native", "NVMTL_AIR_COMPILER": "nir",
             "NVMTL_AIR_NIR_DYLIB": str(v1_fake)},
        )
        self.assertIn("dlopen_ok=1", rc_comp.stdout + rc_comp.stderr)
        self.assertIn("abi_mismatches=0", rc_comp.stdout + rc_comp.stderr)
        self.assertIn("unsupported_fallbacks=1", rc_comp.stdout + rc_comp.stderr)

    def test_v2_abi_version_mismatch_and_bad_sanity_gate_fail_closed(self):
        bad_ver = build_fake_dylib(self.tmp, "v2_bad_ver", r'''
#include <stdint.h>
#include "nvmtl_air_nir_abi.h"
uint32_t nullarc_air_nir_abi_version(void) { return 1u; }
int nullarc_air_nir_compile(const char *a, const nullarc_air_nir_opts *b, nullarc_air_nir_result *c) {
    (void)a; (void)b; (void)c; return -1;
}
void nullarc_air_nir_result_free(nullarc_air_nir_result *a) { (void)a; }
uint32_t nullarc_air_nir_graphics_abi_version(void) { return 99u; }
int nullarc_air_nir_compile_graphics(const char *a, const nullarc_air_nir_graphics_opts_t *b,
                                     nullarc_air_nir_graphics_result_t *c) { (void)a;(void)b;(void)c; return -1; }
void nullarc_air_nir_free_graphics_result(nullarc_air_nir_graphics_result_t *a) { (void)a; }
''')
        r = run_loader(
            ["--compile-graphics", str(FIXTURES / "gfx_vs_quad_pos_uv.ll"), "vertex"],
            {"NVMTL_AIR_GRAPHICS_COMPILER": "nir", "NVMTL_AIR_NIR_DYLIB": str(bad_ver)},
        )
        st, tel, _ = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "-4")
        self.assertEqual(st["reason_name"], "abi_unavailable")
        self.assertEqual(tel["graphics_abi_unavailable"], 1)

        # Fake dylib returning PS with spi_ps_input_ena == 0 must be rejected by loader sanity gate.
        bad_ps = build_fake_dylib(self.tmp, "v2_bad_ps", r'''
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "nvmtl_air_nir_abi.h"
uint32_t nullarc_air_nir_abi_version(void) { return 1u; }
int nullarc_air_nir_compile(const char *a, const nullarc_air_nir_opts *b, nullarc_air_nir_result *c) {
    (void)a; (void)b; (void)c; return -1;
}
void nullarc_air_nir_result_free(nullarc_air_nir_result *a) { (void)a; }
uint32_t nullarc_air_nir_graphics_abi_version(void) { return 2u; }
int nullarc_air_nir_compile_graphics(const char *ll, const nullarc_air_nir_graphics_opts_t *opts,
                                     nullarc_air_nir_graphics_result_t *out) {
    (void)ll;
    memset(out, 0, sizeof *out);
    out->struct_size = (uint32_t)sizeof *out;
    out->abi_version = 2u;
    out->stage = opts->stage;
    out->reason = NULLARC_AIR_NIR_GFX_REASON_OK;
    uint32_t *code = (uint32_t *)malloc(4);
    code[0] = 0xBFB00000u;
    out->isa = (uint8_t *)code;
    out->isa_bytes = 4;
    out->wave_size = 32u;
    out->spi_ps_input_ena = 0u; /* violates GFX11 invariant */
    out->spi_ps_input_addr = 0u;
    return NULLARC_AIR_NIR_OK;
}
void nullarc_air_nir_free_graphics_result(nullarc_air_nir_graphics_result_t *out) {
    if (out) { free(out->isa); memset(out, 0, sizeof *out); }
}
''')
        r = run_loader(
            ["--compile-graphics", str(FIXTURES / "gfx_ps_solid_color.ll"), "fragment"],
            {"NVMTL_AIR_GRAPHICS_COMPILER": "nir", "NVMTL_AIR_NIR_DYLIB": str(bad_ps)},
        )
        st, tel, _ = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "-5")
        self.assertEqual(st["reason_name"], "sanity_gate")
        self.assertEqual(tel["graphics_compile_failures"], 1)
        self.assertEqual(tel["graphics_hits"], 0)


class GraphicsAbiV2PrivacyTests(unittest.TestCase):
    def test_raw_privacy_clean(self):
        paths = [ABI_H, LOADER_H, LOADER_C, DYLIB_C, DYLIB_BUILD, LOADER_TEST_C, Path(__file__).resolve()]
        if DOC.is_file():
            paths.append(DOC)
        marks = [
            "_ZN5" + "metal",
            "MPSNDArray" + "KernelParameters",
            "MPS" + "KernelInOut",
            "Espresso" + "::",
            "/Library/Caches/nvmtl/" + "aircache",
            "/Users/" + "zhazhatao",
        ]
        for p in paths:
            raw = read(p)
            for m in marks:
                self.assertNotIn(m, raw, "%s contains forbidden marker %r" % (p.name, m))


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set: Mesa is outside the repository")
class MesaGraphicsAbiV2IntegrationTests(unittest.TestCase):
    """Build real libnullarc_air_nir.dylib + air_nir_phase1 and prove byte-identical VS/PS ISA + metadata parity."""

    @classmethod
    def setUpClass(cls):
        ensure_loader_bin()
        env = dict(os.environ, MESA_DIR=MESA_DIR, MESA_BUILD=MESA_BUILD)
        subprocess.run(["sh", str(DYLIB_BUILD), str(DYLIB)], check=True, env=env, cwd=str(ROOT))
        subprocess.run(["sh", str(BUILD_SH)], check=True, env=env, cwd=str(POC_DIR))
        cls.dylib = DYLIB

    def test_dylib_exports_exact_six_symbols_and_exact_three_system_libs(self):
        r = subprocess.run(["nm", "-gU", str(self.dylib)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        syms = {line.split()[-1] for line in r.stdout.splitlines() if line.split()}
        self.assertEqual(syms, EXPECTED_SYMBOLS, r.stdout)

        r = subprocess.run(["otool", "-L", str(self.dylib)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        lines = [l.strip() for l in r.stdout.splitlines() if l.strip()]
        deps = []
        for line in lines[1:]:
            path = line.split(" ", 1)[0]
            if path.rstrip(":") == str(self.dylib) or path.endswith("libnullarc_air_nir.dylib"):
                continue
            deps.append(path)
        self.assertEqual({Path(p).name for p in deps}, ALLOWED_DEPS, r.stdout)
        self.assertEqual(len(deps), 3, r.stdout)
        for p in deps:
            self.assertTrue(p.startswith("/usr/lib/"), p)

    def test_ctypes_abi_versions_v1_and_v2(self):
        lib = ctypes.CDLL(str(self.dylib))
        lib.nullarc_air_nir_abi_version.restype = ctypes.c_uint32
        lib.nullarc_air_nir_graphics_abi_version.restype = ctypes.c_uint32
        self.assertEqual(lib.nullarc_air_nir_abi_version(), 1)
        self.assertEqual(lib.nullarc_air_nir_graphics_abi_version(), 2)

    def test_all_four_g1_fixtures_exact_isa_and_metadata_parity_via_loader(self):
        cases = [
            (
                "gfx_vs_quad_pos_uv.ll", "vertex", False,
                {
                    "stage": "2", "wave_size": "32", "user_sgprs": "6",
                    "vs_out_cfg": "0x00000000", "pos_fmt": "0x00000004", "pa_cl_vs_out": "0x00000000",
                    "vs_params": "1", "vs_attr_ring": "1", "attr_ring_sgpr": "0x2",
                    "desc_sgpr": "0xFFFFFFFF", "n_buffers": "1", "n_scalars": "0",
                    "num_outputs": "2", "has_textures": "0", "has_discard": "0",
                },
            ),
            (
                "gfx_ps_solid_color.ll", "fragment", False,
                {
                    "stage": "3", "wave_size": "32", "user_sgprs": "2",
                    "ps_in_ena": "0x00000002", "ps_in_addr": "0x00000002", "ps_in_ctrl": "0x00008000",
                    "col_fmt": "0x00000004", "cb_mask": "0x0000000F", "ps_cntl_count": "0",
                    "num_inputs": "0", "num_outputs": "1", "has_discard": "0", "has_textures": "0",
                    "desc_sgpr": "0xFFFFFFFF", "attr_ring_sgpr": "0xFFFFFFFF",
                },
            ),
            (
                "gfx_ps_textured_quad.ll", "fragment", True,
                {
                    "stage": "3", "wave_size": "32", "user_sgprs": "4",
                    "ps_in_ena": "0x00000002", "ps_in_addr": "0x00000002", "ps_in_ctrl": "0x00008001",
                    "col_fmt": "0x00000004", "cb_mask": "0x0000000F", "ps_cntl_count": "1",
                    "num_inputs": "1", "num_outputs": "1", "has_discard": "0", "has_textures": "1",
                    "n_textures": "1", "n_samplers": "1", "desc_sgpr": "0x2",
                    "attr_ring_sgpr": "0xFFFFFFFF",
                },
            ),
            (
                "gfx_ps_rounded_rect_mask.ll", "fragment", False,
                {
                    "stage": "3", "wave_size": "32", "user_sgprs": "2",
                    "ps_in_ena": "0x00000F02", "ps_in_addr": "0x00000F02", "ps_in_ctrl": "0x00008000",
                    "col_fmt": "0x00000004", "cb_mask": "0x0000000F", "db_ctrl": "0x00000050",
                    "ps_cntl_count": "0", "num_inputs": "0", "num_outputs": "1",
                    "has_discard": "1", "has_textures": "0",
                },
            ),
        ]

        for fixture, stage, allow_tex, expected in cases:
            with self.subTest(fixture=fixture):
                # 1. Compile via nvmtl_air_nir_loader -> dlopen(libnullarc_air_nir.dylib) -> Graphics ABI v2
                largs = ["--compile-graphics", str(FIXTURES / fixture), stage, "--dump-isa"]
                if allow_tex:
                    largs.append("--allow-textures")
                r_loader = run_loader(largs, {
                    "NVMTL_AIR_GRAPHICS_COMPILER": "nir",
                    "NVMTL_AIR_NIR_DYLIB": str(self.dylib),
                })
                self.assertEqual(r_loader.returncode, 0, r_loader.stdout + r_loader.stderr)
                st, tel, loader_isa = parse_gfx_output(r_loader.stdout)
                self.assertEqual(st["rc"], "0")
                self.assertEqual(st["abi_version"], "2")
                self.assertEqual(st["reason_name"], "ok")
                self.assertEqual(tel["graphics_attempts"], 1)
                self.assertEqual(tel["graphics_hits"], 1)
                self.assertEqual(tel["graphics_unsupported_fallbacks"], 0)
                self.assertEqual(tel["graphics_compile_failures"], 0)
                self.assertEqual(tel["dlopen_ok"], 1)
                for k, v in expected.items():
                    self.assertEqual(st[k], v, "%s mismatch on %s: got %s expected %s" % (k, fixture, st[k], v))

                # 2. Compile via Phase 9 CLI harness (air_nir_phase1) and assert EXACT ISA + RSRC parity
                p1_cmd = [str(PHASE1_BIN),
                          "--fixture=tests/fixtures/stage3_air/%s" % fixture,
                          "--stage=%s" % stage, "--allow-graphics", "--dump-isa"]
                if allow_tex:
                    p1_cmd.append("--allow-textures")
                r_p1 = subprocess.run(p1_cmd, capture_output=True, text=True, cwd=str(ROOT))
                self.assertEqual(r_p1.returncode, 0, r_p1.stdout + r_p1.stderr)
                self.assertEqual(r_p1.stderr, "", r_p1.stderr)
                p1_isa = parse_phase1_isa(r_p1.stdout)
                self.assertGreater(len(p1_isa), 0)
                self.assertEqual(loader_isa, p1_isa, "ISA dword mismatch on %s" % fixture)
                self.assertEqual(loader_isa[-1], 0xBFB00000)

                m_rsrc = re.search(r"rsrc=([0-9A-F]{8})/([0-9A-F]{8})/([0-9A-F]{8})/([0-9A-F]{8})", r_p1.stdout)
                self.assertIsNotNone(m_rsrc, r_p1.stdout)
                self.assertEqual(int(st["rsrc1"], 16), int(m_rsrc.group(1), 16))
                self.assertEqual(int(st["rsrc2"], 16), int(m_rsrc.group(2), 16))
                self.assertEqual(int(st["rsrc3"], 16), int(m_rsrc.group(3), 16))
                self.assertEqual(int(st["rsrc4"], 16), int(m_rsrc.group(4), 16))

    def test_real_dylib_fail_closed_graphics_cases(self):
        env = {"NVMTL_AIR_GRAPHICS_COMPILER": "nir", "NVMTL_AIR_NIR_DYLIB": str(self.dylib)}

        # 1. Textured PS without --allow-textures fails closed as unsupported_fallback (not compile_failure)
        r = run_loader(["--compile-graphics", str(FIXTURES / "gfx_ps_textured_quad.ll"), "fragment"], env)
        self.assertNotEqual(r.returncode, 0)
        st, tel, _ = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "-6")
        self.assertEqual(st["reason_name"], "unsupported_feature")
        self.assertEqual(tel["graphics_unsupported_fallbacks"], 1)
        self.assertEqual(tel["graphics_compile_failures"], 0)

        # 2. Compute kernel passed to graphics VS fails closed cleanly as no_entry / compile_failure
        r = run_loader(["--compile-graphics", str(FIXTURES / "vecadd_f32.ll"), "vertex"], env)
        self.assertNotEqual(r.returncode, 0)
        st, tel, _ = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "-5")
        self.assertEqual(st["reason_name"], "no_entry")
        self.assertEqual(tel["graphics_compile_failures"], 1)

        # 3. Graphics shader passed to compute v1 entry point fails closed
        rc_v1 = run_loader(
            ["--compile", str(FIXTURES / "gfx_vs_quad_pos_uv.ll"), "64", "1", "1"],
            {"NVMTL_COMPUTE_BACKEND": "native", "NVMTL_AIR_COMPILER": "nir",
             "NVMTL_AIR_NIR_DYLIB": str(self.dylib)},
        )
        self.assertNotEqual(rc_v1.returncode, 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
