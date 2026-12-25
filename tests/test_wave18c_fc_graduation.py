#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 18C Track 1 (Item 273) offline Function Constant graduation acceptance suite.

Strictly offline / pure userland (zero Metal device, zero GPU submission, zero sudo, zero --live):
  * G1/G2 FC gate parity under the graduated default-ON contract: unset/empty -> 1, exact "1" -> 1,
    exact "0" kill-switch -> 0 (overrides PHASE15=1), unexpected non-empty -> PHASE15 exact "1".
  * Loader unit suite (ASan/UBSan) with the full FC type matrix / digest / kill-switch checks.
  * GFX_TEX_EXT stays exact-"1" default-OFF (not graduated in Wave 18C).
  * Real-dylib (when a libnullarc_air_nir.dylib is available): the full scalar and vector FC type matrix
    fixtures compile with the DEFAULT env (no FC=1, no PHASE15), fold exact values into NIR constants
    (AIR_NIR_DUMP_NIR bit-pattern assertions) and reject under FC=0 even with PHASE15=1.
  * Compute FC path default-ON and FC=0 override; ISA cache distinctness across FC values.
"""
from __future__ import annotations

import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src" / "nmplugin"
FIXTURES = ROOT / "tests" / "fixtures" / "stage3_air_nir"
LEGACY_FIXTURES = ROOT / "tests" / "fixtures" / "stage3_air"
LOADER_TEST_C = ROOT / "tests" / "test_air_nir_loader.c"
LOADER_C = SRC / "nvmtl_air_nir_loader.c"
LOADER_H = SRC / "nvmtl_air_nir_loader.h"
G1_RUNTIME_C = SRC / "nvmtl_native_render_g1_runtime.c"
GFX_LAYOUT_H = SRC / "nvmtl_air_nir_gfx_layout.h"
GFX_LAYOUT_C = SRC / "nvmtl_air_nir_gfx_layout.c"
BARYC_H = SRC / "nvmtl_gfx11_spi_baryc.h"
DOC_NM1 = ROOT / "docs" / "wave18c-nm1-compile-fc.md"
LOADER_BIN = ROOT / "build" / "tests" / "test_air_nir_loader"
LIVE_DYLIB = Path("/Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib")

ENV_DYLIB = os.environ.get("NVMTL_AIR_NIR_DYLIB", "")

SCALARS_FIXTURE = FIXTURES / "w18c_ps_fc_scalars.ll"
VECTORS_FIXTURE = FIXTURES / "w18c_ps_fc_vectors.ll"
COMPUTE_FC_FIXTURE = LEGACY_FIXTURES / "phase18_compute_fc_types.ll"

SCALARS_METAL = ("0:53:true,1:45:-3,2:49:200,3:37:-300,4:41:40000,5:29:-123456,"
                 "6:33:3000000000,7:16:1.5,8:3:-2.25,9:81:-5,10:85:4294967295")

VECTOR_ENTRIES = [
    (0, 54, "true/false"), (1, 55, "true/true/false"), (2, 56, "false/true/true/true"),
    (3, 46, "-3/-4"), (4, 47, "-5/-6/-7"), (5, 48, "-8/-9/-10/-11"),
    (6, 50, "200/201"), (7, 51, "202/203/204"), (8, 52, "205/206/207/208"),
    (9, 38, "-300/-301"), (10, 39, "-302/-303/-304"), (11, 40, "-305/-306/-307/-308"),
    (12, 42, "40000/40001"), (13, 43, "40002/40003/40004"), (14, 44, "40005/40006/40007/40008"),
    (15, 30, "-123456/-123457"), (16, 31, "-123458/-123459/-123460"),
    (17, 32, "-123461/-123462/-123463/-123464"),
    (18, 34, "3000000001/3000000002"), (19, 35, "3000000003/3000000004/3000000005"),
    (20, 36, "3000000006/3000000007/3000000008/3000000009"),
    (21, 17, "1.5/2.5"), (22, 18, "3.5/4.5/5.5"), (23, 19, "6.5/7.5/8.5/9.5"),
    (24, 4, "-2.25/-2.5"), (25, 5, "-2.75/-3.0/-3.25"), (26, 6, "-3.5/-3.75/-4.0/-4.25"),
]


def vector_spec(entries=None) -> str:
    return ",".join(f"{idx}:{dt}:{val}" for idx, dt, val in (entries or VECTOR_ENTRIES))


PARITY_HARNESS_C = r"""
#include <stdio.h>
#include <stddef.h>
#include "nvmtl_air_nir_loader.h"
int nvmtl_g1_runtime_fc_optin_enabled(const char *fc_env, const char *phase15_env);
int main(void) {
    const struct { const char *p15; const char *fc; int want; } cases[] = {
        { NULL, NULL, 1 },      /* Wave 18C graduated default-ON */
        { "", NULL, 1 },
        { "1", NULL, 1 },
        { "1", "0", 0 },        /* exact FC=0 kill-switch overrides PHASE15=1 */
        { "1", "1", 1 },
        { NULL, "1", 1 },
        { NULL, "true", 0 },    /* unexpected value falls back to PHASE15 exact "1" */
        { "0", "1", 1 },
        { "0", NULL, 1 },       /* PHASE15=0 does not disable default-ON FC */
        { "1", "true", 1 },
        { "true", "1", 1 },
        { NULL, "", 1 },        /* empty == unset -> default-ON */
        { "1", "1 ", 1 },
        { "0", "0", 0 },
    };
    int fails = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const int g2 = nvmtl_air_nir_fc_selected(cases[i].p15, cases[i].fc);
        const int g1 = nvmtl_g1_runtime_fc_optin_enabled(cases[i].fc, cases[i].p15);
        if (g1 != g2 || g2 != cases[i].want) {
            fprintf(stderr, "FAIL case %zu p15=%s fc=%s g1=%d g2=%d want=%d\n",
                    i, cases[i].p15 ? cases[i].p15 : "(null)",
                    cases[i].fc ? cases[i].fc : "(null)", g1, g2, cases[i].want);
            fails++;
        }
    }
    printf("w18c_fc_gate_parity: %s (%zu cases)\n", fails ? "FAIL" : "PASS",
           sizeof cases / sizeof cases[0]);
    return fails ? 1 : 0;
}
"""

G1_PARITY_SOURCES = [
    "nvmtl_native_render_g2_runtime.c", "nvmtl_native_render_g2.c",
    "nvmtl_pm4_gfx11_render_ext.c", "nvmtl_native_render_g1_runtime.c",
    "nvmtl_native_iosurface_vmidb.c", "nvmtl_native_render_g1_plan.c",
    "nvmtl_native_render_g1_exec.c", "nvmtl_air_nir_loader.c",
    "nvmtl_pm4_gfx11_render.c", "nvmtl_pm4_gfx11_tex.c", "nvmtl_pm4_compute.c",
    "nvmtl_native_async.c", "nvmtl_native_runtime.c",
]


def read(p: Path) -> str:
    return p.read_text(encoding="utf-8")


def nice_argv(argv):
    return (["nice", "-n", "15"] + list(argv)) if shutil.which("nice") else list(argv)


def clean_env(extra: dict[str, str] | None = None) -> dict[str, str]:
    env = {
        k: v
        for k, v in os.environ.items()
        if not k.startswith("NVMTL_")
        and not k.startswith("NULLARC_AIR_")
        and k not in ("AIR_NIR_DUMP_NIR", "AIR_SCAN_VERBOSE", "ASAN_OPTIONS")
    }
    if extra:
        env.update(extra)
    return env


def available_dylib() -> Path | None:
    if ENV_DYLIB and Path(ENV_DYLIB).is_file():
        return Path(ENV_DYLIB)
    for cand in (ROOT / "build" / "stage3_wave10" / "libnullarc_air_nir.dylib",
                 ROOT / "tools" / "stage3_air_nir_poc" / "libnullarc_air_nir.dylib",
                 LIVE_DYLIB):
        if cand.is_file():
            return cand
    return None


def ensure_loader_bin() -> Path:
    sources = [LOADER_TEST_C, LOADER_C, LOADER_H, SRC / "nvmtl_air_nir_abi.h",
               SRC / "nvmtl_pm4_compute.c", SRC / "nvmtl_native_compute.c",
               GFX_LAYOUT_H, GFX_LAYOUT_C, BARYC_H]
    if LOADER_BIN.is_file():
        bm = LOADER_BIN.stat().st_mtime
        if all(not p.exists() or p.stat().st_mtime <= bm for p in sources):
            return LOADER_BIN
    LOADER_BIN.parent.mkdir(parents=True, exist_ok=True)
    cmd = ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
           "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-Isrc/nmplugin",
           str(LOADER_TEST_C), str(LOADER_C), str(SRC / "nvmtl_pm4_compute.c"),
           str(SRC / "nvmtl_native_compute.c"), "-o", str(LOADER_BIN)]
    r = subprocess.run(nice_argv(cmd), cwd=str(ROOT), capture_output=True, text=True, timeout=900,
                       env=clean_env())
    if r.returncode != 0:
        raise AssertionError(f"compile test_air_nir_loader failed:\n{r.stdout}\n{r.stderr}")
    return LOADER_BIN


def run_loader(args, env_extra=None):
    binp = ensure_loader_bin()
    env = clean_env({"ASAN_OPTIONS": "detect_leaks=0"})
    if env_extra:
        env.update(env_extra)
    return subprocess.run([str(binp)] + list(args), capture_output=True, text=True,
                          cwd=str(ROOT), env=env, timeout=600)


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


def parse_gfx(text: str):
    status = tel = isa = None
    for line in text.splitlines():
        if line.startswith("GFX_STATUS "):
            status = parse_kv(line[len("GFX_STATUS "):])
        elif line.startswith("GFX_TELEMETRY "):
            tel = parse_kv(line[len("GFX_TELEMETRY "):])
        elif line.startswith("GFX_ISA "):
            isa = [int(x, 16) for x in line[len("GFX_ISA "):].split()]
    return status, tel, isa


def parse_compute(text: str):
    status = tel = isa = None
    for line in text.splitlines():
        if line.startswith("STATUS "):
            status = parse_kv(line[len("STATUS "):])
        elif line.startswith("TELEMETRY "):
            tel = parse_kv(line[len("TELEMETRY "):])
        elif line.startswith("COMPUTE_ISA "):
            isa = [int(x, 16) for x in line[len("COMPUTE_ISA "):].split()]
    return status, tel, isa


def gfx_env(extra: dict[str, str] | None = None, dylib: Path | None = None) -> dict[str, str]:
    e = {"NVMTL_AIR_GRAPHICS_COMPILER": "nir", "NVMTL_AIR_NIR_CACHE": "0"}
    if dylib is not None:
        e["NVMTL_AIR_NIR_DYLIB"] = str(dylib)
    if extra:
        e.update(extra)
    return e


def compute_env(extra: dict[str, str] | None = None, dylib: Path | None = None) -> dict[str, str]:
    e = {"NVMTL_COMPUTE_BACKEND": "native", "NVMTL_AIR_COMPILER": "nir",
         "NVMTL_AIR_NIR_CACHE": "0"}
    if dylib is not None:
        e["NVMTL_AIR_NIR_DYLIB"] = str(dylib)
    if extra:
        e.update(extra)
    return e


class Wave18CFCGraduationContract(unittest.TestCase):
    def test_gate_default_on_killswitch_source(self) -> None:
        lc = read(LOADER_C)
        lh = read(LOADER_H)
        g1 = read(G1_RUNTIME_C)
        self.assertIn("int nvmtl_air_nir_fc_selected(const char *phase15_env, const char *fc_env)", lc)
        self.assertIn("if (fc_env[0] == '0' && fc_env[1] == '\\0')", lc)
        self.assertIn("if (fc_env[0] == '1' && fc_env[1] == '\\0')", lc)
        self.assertIn("return nvmtl_air_nir_fc_selected(getenv(NVMTL_AIR_NIR_ENV_PHASE15), "
                      "getenv(NVMTL_AIR_NIR_ENV_FC));", lc)
        start = lc.index("int nvmtl_air_nir_fc_selected(const char *phase15_env, const char *fc_env)")
        end = lc.index("\n}", start)
        body = lc[start:end]
        self.assertIn("return 1;", body)
        # G1 mirror delegates identically.
        g1s = g1.index("int nvmtl_g1_runtime_fc_optin_enabled(")
        g1e = g1.index("\n}", g1s)
        self.assertIn("return nvmtl_air_nir_fc_selected(phase15_env, fc_env);", g1[g1s:g1e])
        # Loader never force-enables FC via setenv.
        self.assertNotIn("setenv(\"NVMTL_AIR_COMPILER_FC\"", lc)
        # GFX_TEX_EXT stays exact-"1" default-OFF (not graduated).
        self.assertIn("int nvmtl_air_nir_gfx_tex_ext_selected(const char *gfx_tex_ext_env)", lc)
        gs = lc.index("int nvmtl_air_nir_gfx_tex_ext_selected(const char *gfx_tex_ext_env)")
        ge = lc.index("\n}", gs)
        self.assertIn("gfx_tex_ext_env[0] == '1' && gfx_tex_ext_env[1] == '\\0'", lc[gs:ge])
        self.assertIn("return nvmtl_air_nir_gfx_tex_ext_selected(getenv(NVMTL_AIR_NIR_ENV_GFX_TEX_EXT)) ||",
                      lc)
        self.assertIn("default-OFF", lh)
        self.assertIn("DEFAULT-ON", lh)

    def test_g1_g2_gate_parity_harness(self) -> None:
        with tempfile.TemporaryDirectory(prefix="w18c-parity-") as td:
            td_path = Path(td)
            src = td_path / "parity.c"
            src.write_text(PARITY_HARNESS_C, encoding="utf-8")
            exe = td_path / "parity"
            cmd = [
                "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-Isrc/nmplugin", str(src), *[str(SRC / s) for s in G1_PARITY_SOURCES],
                "-lm", "-o", str(exe),
            ]
            comp = subprocess.run(nice_argv(cmd), cwd=str(ROOT), capture_output=True, text=True,
                                  timeout=600, env=clean_env())
            self.assertEqual(comp.returncode, 0, f"parity harness compile failed: {comp.stderr[:1500]}")
            run = subprocess.run(nice_argv([str(exe)]), cwd=str(ROOT), capture_output=True, text=True,
                                 timeout=120, env=clean_env({"ASAN_OPTIONS": "detect_leaks=0"}))
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("w18c_fc_gate_parity: PASS (14 cases)", run.stdout)

    def test_loader_unit_suite_passes_asan_ubsan(self) -> None:
        r = run_loader([])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("test_air_nir_loader: PASS", r.stdout)
        src = read(LOADER_TEST_C)
        for tok in (
            "test_wave18b_fc_gate_and_type_guard",
            "test_wave18c_fc_type_matrix_digest",
            "nvmtl_air_nir_fc_selected(NULL, NULL), 1",
            "nvmtl_air_nir_fc_selected(\"1\", \"0\"), 0",
            "AIR function constant type '%s' is not supported at runtime (fail closed)",
            '"int8", "uint8", "int16", "uint16", "int32", "uint32", "int64", "uint64"',
            '"bfloat"',
        ):
            self.assertIn(tok, src, tok)

    def test_doc_and_privacy(self) -> None:
        doc = read(DOC_NM1)
        for tok in (
            "NVMTL_AIR_COMPILER_FC", "default-ON", "FC=0", "PHASE15=1",
            "GFX_TEX_EXT", "int8", "fc_type_layout", "w18c_ps_fc_scalars.ll",
            "w18c_ps_fc_vectors.ll", "kKextBuild",
        ):
            self.assertIn(tok, doc, f"docs/wave18c-nm1-compile-fc.md missing {tok!r}")
        forbidden = [
            re.compile("/" + "Users/(?!" + "Shared/)"),
            re.compile("Library/Caches/" + "nvmtl"),
        ]
        targets = [LOADER_C, LOADER_H, DOC_NM1, Path(__file__),
                   SCALARS_FIXTURE, VECTORS_FIXTURE]
        for p in targets:
            txt = read(p)
            for pat in forbidden:
                self.assertIsNone(pat.search(txt), f"privacy violation {pat.pattern!r} in {p}")


class Wave18CFCGraduationRealDylibTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.dylib = available_dylib()
        if cls.dylib is None:
            raise unittest.SkipTest("no libnullarc_air_nir.dylib available")

    def _compile_gfx(self, fixture: Path, fc_metal: str, env_extra=None, dump_nir=False, g2=False):
        extra = {"AIR_NIR_DUMP_NIR": "1"} if dump_nir else {}
        env = gfx_env(extra, dylib=self.dylib)
        if env_extra:
            env.update(env_extra)
        args = ["--compile-graphics", str(fixture), "fragment", "--dump-isa", "--fc-metal=" + fc_metal]
        if g2:
            args.append("--g2")
        return run_loader(args, env)

    def test_scalar_matrix_default_on_exact_fold(self) -> None:
        r = self._compile_gfx(SCALARS_FIXTURE, SCALARS_METAL, dump_nir=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_gfx(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(tel["graphics_hits"], "1", tel)
        self.assertEqual(tel["graphics_unsupported_fallbacks"], "0", tel)
        self.assertEqual(tel["graphics_compile_failures"], "0", tel)
        self.assertEqual(tel["dlopen_ok"], "1", tel)
        self.assertTrue(isa and isa[-1] == 0xBFB00000)
        # Exact folded values in the NIR dump (default env: no NVMTL_AIR_COMPILER_FC=1 needed).
        for tok in (
            "load_const (0x01)",
            "load_const (0xfd = -3 = 253)",
            "load_const (0xc8 = -56 = 200)",
            "load_const (0xd4 = -44 = 212)",
            "load_const (0xfe = -2 = 254)",
            "load_const (0x40 = 64)",
            "load_const (0x9c = -100 = 156)",
            "load_const (0xfffe1dc0",
            "load_const (0xb2d05e00",
            "load_const (0x3e = 62)",
            "load_const (0xc0100000 = -2.250000",
            "load_const (0xfffffffb",
            "load_const (0xffffffff",
            "load_const (0x4fd9678c",  # exact float32 sum of all 11 folded scalars
        ):
            self.assertIn(tok, r.stdout, f"scalar FC NIR dump missing {tok!r}")
        self.assertIn("w18c_ps_fc_scalars", r.stdout)

        # G2 bridge entry point: default env compiles the same matrix.
        r_g2 = self._compile_gfx(SCALARS_FIXTURE, SCALARS_METAL, g2=True)
        self.assertEqual(r_g2.returncode, 0, r_g2.stdout + r_g2.stderr)
        st_g2, tel_g2, _ = parse_gfx(r_g2.stdout + r_g2.stderr)
        self.assertEqual(st_g2["rc"], "0", st_g2)
        self.assertEqual(tel_g2["graphics_hits"], "1", tel_g2)

    def test_vector_matrix_default_on_exact_fold(self) -> None:
        r = self._compile_gfx(VECTORS_FIXTURE, vector_spec(), dump_nir=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_gfx(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(tel["graphics_hits"], "1", tel)
        self.assertEqual(tel["graphics_compile_failures"], "0", tel)
        self.assertEqual(tel["dlopen_ok"], "1", tel)
        self.assertTrue(isa and isa[-1] == 0xBFB00000)
        # Exact packed little-endian folded constants for every vector family (2/3/4 components).
        for tok in (
            "load_const (0x01)", "load_const (0x00)", "load_const (0x01010100",
            "load_const (0xfd = -3 = 253)", "load_const (0xfc = -4 = 252)",
            "load_const (0xf5f6f7f8",
            "load_const (0xc8 = -56 = 200)", "load_const (0xc9 = -55 = 201)",
            "load_const (0xd0cfcecd",
            "load_const (0xfed3fed4", "load_const (0xfed1fed2", "load_const (0xfecefecf",
            "load_const (0xfeccfecd",
            "load_const (0x9c419c40", "load_const (0x9c439c42", "load_const (0x9c469c45",
            "load_const (0x9c489c47",
            "load_const (0xfffe1dbf", "load_const (0xfffe1dbc", "load_const (0xfffe1dbb",
            "load_const (0xfffe1db8",
            "load_const (0xb2d05e01", "load_const (0xb2d05e05", "load_const (0xb2d05e09",
            "load_const (0x41003e00", "load_const (0x44804300", "load_const (0x47804680",
            "load_const (0x48c04840",
            "load_const (0xc0100000 = -2.250000", "load_const (0xc0200000 = -2.500000",
            "load_const (0xc0500000 = -3.250000", "load_const (0xc0600000 = -3.500000",
            "load_const (0xc0800000 = -4.000000", "load_const (0xc0880000 = -4.250000",
            "load_const (0x50c928fc",  # exact float32 sum of all 27 folded vectors
        ):
            self.assertIn(tok, r.stdout, f"vector FC NIR dump missing {tok!r}")

        # Mutating one vector constant in every family must change the compiled ISA.
        mutations = {
            "bool4": (2, 56, "false/true/true/false"),
            "char4": (5, 48, "-8/-9/-10/-12"),
            "uchar4": (8, 52, "205/206/207/209"),
            "short4": (11, 40, "-305/-306/-307/-309"),
            "ushort4": (14, 44, "40005/40006/40007/40009"),
            "int4": (17, 32, "-123461/-123462/-123463/-123400"),
            "uint4": (20, 36, "3000000006/3000000007/3000000008/3000000010"),
            "half4": (23, 19, "6.5/7.5/8.5/10.5"),
            "float4": (26, 6, "-3.5/-3.75/-4.0/-4.5"),
        }
        for label, (idx, dt, val) in mutations.items():
            entries = [e if e[0] != idx else (idx, dt, val) for e in VECTOR_ENTRIES]
            rm = self._compile_gfx(VECTORS_FIXTURE, vector_spec(entries))
            self.assertEqual(rm.returncode, 0, f"{label}: {rm.stdout}\n{rm.stderr}")
            _, _, isa_mut = parse_gfx(rm.stdout + rm.stderr)
            self.assertNotEqual(isa_mut, isa, f"{label}: vector FC mutation must change ISA")

    def test_kill_switch_overrides_phase15_default_on(self) -> None:
        for env_extra in ({"NVMTL_AIR_COMPILER_FC": "0"},
                          {"NVMTL_AIR_COMPILER_PHASE15": "1", "NVMTL_AIR_COMPILER_FC": "0"}):
            with self.subTest(env=env_extra):
                r = self._compile_gfx(SCALARS_FIXTURE, SCALARS_METAL, env_extra=env_extra)
                self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
                st, tel, isa = parse_gfx(r.stdout + r.stderr)
                self.assertEqual(st["rc"], "-6", st)
                self.assertEqual(st["reason_name"], "unsupported_feature", st)
                self.assertEqual(
                    st.get("diag"),
                    "AIR function constants graphics modules are not supported at runtime (fail closed)",
                    st)
                self.assertEqual(tel["dlopen_ok"], "0", tel)
                self.assertEqual(tel["graphics_unsupported_fallbacks"], "1", tel)
                self.assertEqual(tel["graphics_compile_failures"], "0", tel)
                self.assertIsNone(isa)

        # Unexpected non-empty value alone falls back to PHASE15 (unset) -> OFF.
        r_true = self._compile_gfx(SCALARS_FIXTURE, SCALARS_METAL,
                                   env_extra={"NVMTL_AIR_COMPILER_FC": "true"})
        self.assertNotEqual(r_true.returncode, 0, r_true.stdout + r_true.stderr)
        st_t, tel_t, _ = parse_gfx(r_true.stdout + r_true.stderr)
        self.assertEqual(st_t["rc"], "-6", st_t)
        self.assertEqual(tel_t["dlopen_ok"], "0", tel_t)

    def test_compute_fc_default_on_and_killswitch(self) -> None:
        types_metal = ("0:53:true,1:29:3,2:33:7,3:3:1.5,4:16:0.5,"
                       "5:4:1.0/2.0,6:6:0.25/0.5/0.75/1.0")
        r = run_loader(["--compile", str(COMPUTE_FC_FIXTURE), "16", "16", "1", "--dump-isa",
                        "--fc-metal=" + types_metal], compute_env(dylib=self.dylib))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_compute(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(st["layout_valid"], "1", st)
        self.assertEqual(tel["hits"], "1", tel)
        self.assertEqual(tel["dlopen_ok"], "1", tel)
        self.assertTrue(isa and isa[-1] == 0xBFB00000)

        r_off = run_loader(["--compile", str(COMPUTE_FC_FIXTURE), "16", "16", "1",
                            "--fc-metal=" + types_metal],
                           compute_env({"NVMTL_AIR_COMPILER_FC": "0"}, dylib=self.dylib))
        self.assertNotEqual(r_off.returncode, 0, r_off.stdout + r_off.stderr)
        st_o, tel_o, isa_o = parse_compute(r_off.stdout + r_off.stderr)
        self.assertEqual(st_o["rc"], "-6", st_o)
        self.assertEqual(st_o.get("diag"),
                         "AIR function constants are not supported at runtime (fail closed)", st_o)
        self.assertEqual(tel_o["dlopen_ok"], "0", tel_o)
        self.assertIsNone(isa_o)

    def test_cache_distinctness_default_on(self) -> None:
        with tempfile.TemporaryDirectory(prefix="w18c-fc-cache-") as td:
            cdir = Path(td) / "isa"
            env = gfx_env({"NVMTL_AIR_NIR_CACHE": "1", "NVMTL_AIR_NIR_CACHE_DIR": str(cdir)},
                          dylib=self.dylib)

            def run_spec(spec):
                r = run_loader(["--compile-graphics", str(SCALARS_FIXTURE), "fragment", "--dump-isa",
                                "--fc-metal=" + spec], env)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                st, tel, isa = parse_gfx(r.stdout + r.stderr)
                self.assertEqual(st["rc"], "0", st)
                return tel, isa

            tel1, isa1 = run_spec(SCALARS_METAL)
            self.assertEqual((tel1["cache_misses"], tel1["cache_stores"], tel1["cache_hits"]),
                             ("1", "1", "0"), tel1)
            tel2, isa2 = run_spec(SCALARS_METAL)
            self.assertEqual((tel2["cache_misses"], tel2["cache_stores"], tel2["cache_hits"]),
                             ("0", "0", "1"), tel2)
            self.assertEqual(isa1, isa2)
            mutated = SCALARS_METAL.replace("8:3:-2.25", "8:3:-2.5")
            self.assertNotEqual(mutated, SCALARS_METAL)
            tel3, isa3 = run_spec(mutated)
            self.assertEqual((tel3["cache_misses"], tel3["cache_stores"], tel3["cache_hits"]),
                             ("1", "1", "0"), tel3)
            self.assertNotEqual(isa1, isa3)
            self.assertGreaterEqual(len(list(cdir.glob("*.nmisa"))), 2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
