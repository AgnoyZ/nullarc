#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 18B Track C (Item 272) offline Function Constant hardening & graduation-readiness suite.

Strictly offline / pure userland (zero Metal device, zero GPU submission, zero sudo, zero --live):
  * G1/G2 FC gate parity across all (NVMTL_AIR_COMPILER_PHASE15, NVMTL_AIR_COMPILER_FC) combinations,
    compiled from the real g1_runtime.c + loader.c sources under ASan/UBSan.
  * Loader unit suite (ASan/UBSan) with the Wave 18B FC type-guard and cache-key distinctness tests.
  * Unsupported FC types (double/struct/array/matrix) fail closed pre-dlopen with deterministic diagnostics
    on both compute and graphics paths (no real dylib needed).
  * Real-dylib FC matrix (when a libnullarc_air_nir.dylib is available): scalar/vector types across VS+PS,
    multi-FC modules, is_function_constant_defined defined/undefined x required/optional, compute-stage FC
    path, Wave 18C graduated default-ON + exact FC=0 kill-switch override, ISA cache-key distinctness across
    values/index sets.
  * Probe fc_matrix opt-in scene contract (default 10 scenes unchanged) and readiness doc / privacy audit.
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
FIXTURES = ROOT / "tests" / "fixtures" / "stage3_air"
LOADER_TEST_C = ROOT / "tests" / "test_air_nir_loader.c"
LOADER_C = SRC / "nvmtl_air_nir_loader.c"
LOADER_H = SRC / "nvmtl_air_nir_loader.h"
G1_RUNTIME_C = SRC / "nvmtl_native_render_g1_runtime.c"
DOC = ROOT / "docs" / "wave18b-fc-readiness.md"
PROBE_SRC = ROOT / "tools" / "metal_wave17_coverage_probe.m"
LOADER_BIN = ROOT / "build" / "tests" / "test_air_nir_loader"

DYLIB_ENV = os.environ.get("NVMTL_AIR_NIR_DYLIB", "")
DYLIB_CANDIDATES = [
    ROOT / "build" / "stage3_phase18" / "libnullarc_air_nir.dylib",
    ROOT / "build" / "stage3_wave10" / "libnullarc_air_nir.dylib",
    ROOT / "tools" / "stage3_air_nir_poc" / "libnullarc_air_nir.dylib",
    Path("/Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib"),
]

PARITY_HARNESS_C = r"""
#include <stdio.h>
#include <stddef.h>
#include "nvmtl_air_nir_loader.h"
int nvmtl_g1_runtime_fc_optin_enabled(const char *fc_env, const char *phase15_env);
int main(void) {
    const struct { const char *p15; const char *fc; int want; } cases[] = {
        { NULL, NULL, 1 },      /* Wave 18C: FC is default-ON for AIR-NIR opt-in processes */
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
        { "1", "1 ", 1 },       /* unexpected value falls back to PHASE15=1 */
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
    printf("fc_gate_parity: %s (%zu cases)\n", fails ? "FAIL" : "PASS",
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


def ensure_loader_bin() -> Path:
    sources = [LOADER_TEST_C, LOADER_C, LOADER_H, SRC / "nvmtl_air_nir_abi.h",
               SRC / "nvmtl_pm4_compute.c", SRC / "nvmtl_native_compute.c",
               SRC / "nvmtl_air_nir_gfx_layout.h", SRC / "nvmtl_air_nir_gfx_layout.c",
               SRC / "nvmtl_air_nir_fc_encode.h", SRC / "nvmtl_air_nir_fc_encode.c"]
    if LOADER_BIN.is_file():
        bm = LOADER_BIN.stat().st_mtime
        if all(not p.exists() or p.stat().st_mtime <= bm for p in sources):
            return LOADER_BIN
    LOADER_BIN.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-Isrc/nmplugin",
        str(LOADER_TEST_C), str(LOADER_C), str(SRC / "nvmtl_pm4_compute.c"),
        str(SRC / "nvmtl_native_compute.c"), "-o", str(LOADER_BIN),
    ]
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
    return subprocess.run(nice_argv([str(binp)] + list(args)), capture_output=True, text=True,
                          cwd=str(ROOT), env=env, timeout=600)


def available_dylib() -> Path | None:
    if DYLIB_ENV and Path(DYLIB_ENV).is_file():
        return Path(DYLIB_ENV)
    for cand in DYLIB_CANDIDATES:
        if cand.is_file():
            return cand
    return None


def compute_env(extra=None, dylib: Path | None = None):
    e = {
        "NVMTL_COMPUTE_BACKEND": "native",
        "NVMTL_AIR_COMPILER": "nir",
        "NVMTL_AIR_NIR_DYLIB": str(dylib or available_dylib()),
        "NVMTL_AIR_NIR_CACHE": "0",
    }
    if extra:
        e.update(extra)
    return e


def gfx_env(extra=None, dylib: Path | None = None):
    e = {
        "NVMTL_AIR_GRAPHICS_COMPILER": "nir",
        "NVMTL_AIR_NIR_DYLIB": str(dylib or available_dylib()),
        "NVMTL_AIR_NIR_CACHE": "0",
    }
    if extra:
        e.update(extra)
    return e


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


def compile_gfx(fixture: Path, stage: str, fc_metal: str | None = None, fc_spec: str | None = None,
                env_extra=None, g2: bool = False, dylib: Path | None = None):
    argv = ["--compile-graphics", str(fixture), stage, "--dump-isa"]
    if g2:
        argv.append("--g2")
    if fc_metal:
        argv.append("--fc-metal=" + fc_metal)
    if fc_spec:
        argv.append("--fc-spec=" + fc_spec)
    return run_loader(argv, gfx_env(env_extra, dylib=dylib))


def compile_cs(fixture: Path, fc_metal: str | None = None, fc_spec: str | None = None,
               env_extra=None, dylib: Path | None = None, tg=(16, 16, 1)):
    argv = ["--compile", str(fixture), str(tg[0]), str(tg[1]), str(tg[2]), "--dump-isa"]
    if fc_metal:
        argv.append("--fc-metal=" + fc_metal)
    if fc_spec:
        argv.append("--fc-spec=" + fc_spec)
    return run_loader(argv, compute_env(env_extra, dylib=dylib))


TYPES_SPEC = ("enable=true;count=3;mask=7;scale=1.5;gain=0.5;"
              "offset=1.0,2.0;tint=0.25,0.5,0.75,1.0")
TYPES_METAL = "0:53:true,1:29:3,2:33:7,3:3:1.5,4:16:0.5,5:4:1.0/2.0,6:6:0.25/0.5/0.75/1.0"

BAD_FC_FIXTURES = [
    ("phase18_fc_unsupported_double.ll", "double", "fragment"),
    ("phase18_fc_unsupported_struct.ll", "struct.fcparams", "fragment"),
    ("phase18_fc_unsupported_array.ll", "float[4]", "fragment"),
    ("phase18_fc_unsupported_matrix.ll", "float2x2", "fragment"),
    ("phase18_compute_fc_unsupported_double.ll", "double", "compute"),
]


class Wave18BFCContractTests(unittest.TestCase):
    def test_gate_default_on_killswitch_and_g1_parity_source(self) -> None:
        lc = read(LOADER_C)
        lh = read(LOADER_H)
        g1 = read(G1_RUNTIME_C)
        self.assertIn("int nvmtl_air_nir_fc_selected(const char *phase15_env, const char *fc_env)", lc)
        self.assertIn("if (granular_env[0] == '0' && granular_env[1] == '\\0')", lc)
        # Wave 18C graduated default-ON: exact "0" kill-switch checked first, unset/empty -> 1.
        self.assertIn("if (fc_env[0] == '0' && fc_env[1] == '\\0')", lc)
        self.assertIn("return nvmtl_air_nir_fc_selected(getenv(NVMTL_AIR_NIR_ENV_PHASE15), "
                      "getenv(NVMTL_AIR_NIR_ENV_FC));", lc)
        self.assertIn("NVMTL_AIR_COMPILER_FC", lh)
        self.assertIn("DEFAULT-ON", lh)
        start = g1.index("int nvmtl_g1_runtime_fc_optin_enabled(")
        end = g1.index("\n}", start)
        body = g1[start:end]
        self.assertIn("return nvmtl_air_nir_fc_selected(phase15_env, fc_env);", body)
        self.assertNotIn("fc_env[0] == '1'", body)
        # Loader never force-enables FC via setenv.
        self.assertNotIn("setenv(\"NVMTL_AIR_COMPILER_FC\"", lc)
        # GFX_TEX_EXT stays exact-"1" default-OFF in Wave 18C.
        self.assertIn("int nvmtl_air_nir_gfx_tex_ext_selected(const char *gfx_tex_ext_env)", lc)
        # Unsupported FC type guard exists on both compute and graphics paths.
        self.assertIn("air_fc_metadata_types_supported(ll, fc_type_err, sizeof fc_type_err)", lc)
        self.assertEqual(lc.count("air_fc_metadata_types_supported(ll, fc_type_err, sizeof fc_type_err)"), 2)
        self.assertIn("AIR function constant type '%.*s' is not supported at runtime (fail closed)", lc)

    def test_fc_matrix_fixtures_present(self) -> None:
        expected = {
            "phase18_gfx_vs_fc_types.ll": ['!"bool"', '!"int"', '!"uint"', '!"float"',
                                           '!"half"', '!"float2"', '!"float4"'],
            "phase18_gfx_ps_fc_types.ll": ['!"bool"', '!"int"', '!"uint"', '!"float"',
                                           '!"half"', '!"float2"', '!"float4"'],
            "phase18_gfx_ps_fc_multi.ll": ['!"bool"', '!"float"', '!"int"', '!"float4"'],
            "phase18_gfx_ps_fc_defined.ll": ["air.is_function_constant_defined", "i1 true", "i1 false"],
            "phase18_compute_fc_types.ll": ["!air.kernel", '!"bool"', '!"int"', '!"uint"',
                                            '!"float"', '!"half"', '!"float2"', '!"float4"'],
            "phase18_fc_unsupported_double.ll": ['!"double"'],
            "phase18_fc_unsupported_struct.ll": ['!"struct.fcparams"'],
            "phase18_fc_unsupported_array.ll": ['!"float[4]"'],
            "phase18_fc_unsupported_matrix.ll": ['!"float2x2"'],
            "phase18_compute_fc_unsupported_double.ll": ['!"double"', "!air.kernel"],
        }
        for name, tokens in expected.items():
            p = FIXTURES / name
            self.assertTrue(p.is_file(), f"missing fixture {name}")
            txt = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", txt, name)
            self.assertIn("!air.function_constants", txt, name)
            for tok in tokens:
                self.assertIn(tok, txt, f"{name} missing {tok!r}")

    def test_loader_unit_suite_passes_asan_ubsan(self) -> None:
        r = run_loader([])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("test_air_nir_loader: PASS", r.stdout)
        ltc = read(LOADER_TEST_C)
        for needle in (
            "test_wave18b_fc_gate_and_type_guard",
            "test_wave18b_fc_cache_key_distinctness",
            "w18b_fc_cache_key",
            "AIR function constant type '%s' is not supported at runtime (fail closed)",
            "AIR function constant metadata node !9 is missing (fail closed)",
        ):
            self.assertIn(needle, ltc, needle)

    def test_g1_g2_gate_parity_harness(self) -> None:
        with tempfile.TemporaryDirectory(prefix="w18b-parity-") as td:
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
            self.assertIn("fc_gate_parity: PASS (12 cases)", run.stdout)

    def test_unsupported_fc_types_fail_closed_pre_dlopen(self) -> None:
        missing = "/nonexistent/nullarc-w18b-fc-hardening.dylib"
        for fx_name, fc_type, kind in BAD_FC_FIXTURES:
            fx = FIXTURES / fx_name
            want = f"AIR function constant type '{fc_type}' is not supported at runtime (fail closed)"
            with self.subTest(fixture=fx_name):
                if kind == "fragment":
                    # FC=1 -> deterministic type guard, pre-dlopen.
                    r = compile_gfx(fx, "fragment", fc_spec="gain=0.5",
                                    env_extra={"NVMTL_AIR_COMPILER_FC": "1",
                                               "NVMTL_AIR_NIR_DYLIB": missing},
                                    dylib=Path(missing))
                    self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
                    st, tel, isa = parse_gfx(r.stdout + r.stderr)
                    self.assertEqual(st["rc"], "-6", st)
                    self.assertEqual(st["reason_name"], "unsupported_feature", st)
                    self.assertEqual(st.get("diag"), want, st)
                    self.assertEqual(tel["dlopen_ok"], "0", tel)
                    self.assertEqual(tel["graphics_unsupported_fallbacks"], "1", tel)
                    self.assertEqual(tel["graphics_compile_failures"], "0", tel)
                    self.assertIsNone(isa)

                    # Wave 18C default-ON (FC unset): the type guard still fails closed pre-dlopen.
                    r_def = compile_gfx(fx, "fragment", fc_spec="gain=0.5", dylib=Path(missing))
                    self.assertNotEqual(r_def.returncode, 0, r_def.stdout + r_def.stderr)
                    st_def, tel_def, _ = parse_gfx(r_def.stdout + r_def.stderr)
                    self.assertEqual(st_def["rc"], "-6", st_def)
                    self.assertEqual(st_def.get("diag"), want, st_def)
                    self.assertEqual(tel_def["dlopen_ok"], "0", tel_def)

                    # PHASE15=1 + FC=0 -> strict kill-switch keeps the pre-dlopen refusal.
                    r_fc0 = compile_gfx(fx, "fragment", fc_spec="gain=0.5",
                                        env_extra={"NVMTL_AIR_COMPILER_PHASE15": "1",
                                                   "NVMTL_AIR_COMPILER_FC": "0"},
                                        dylib=Path(missing))
                    self.assertNotEqual(r_fc0.returncode, 0)
                    st0, tel0, _ = parse_gfx(r_fc0.stdout + r_fc0.stderr)
                    self.assertEqual(st0["rc"], "-6", st0)
                    self.assertEqual(
                        st0.get("diag"),
                        "AIR function constants graphics modules are not supported at runtime (fail closed)",
                        st0)
                    self.assertEqual(tel0["dlopen_ok"], "0", tel0)
                else:
                    r = compile_cs(fx, fc_spec="gain=0.5",
                                   env_extra={"NVMTL_AIR_COMPILER_FC": "1",
                                              "NVMTL_AIR_NIR_DYLIB": missing},
                                   dylib=Path(missing))
                    self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
                    st, tel, isa = parse_compute(r.stdout + r.stderr)
                    self.assertEqual(st["rc"], "-6", st)
                    self.assertEqual(st.get("diag"), want, st)
                    self.assertEqual(tel["dlopen_ok"], "0", tel)
                    self.assertEqual(tel["unsupported_fallbacks"], "1", tel)
                    self.assertEqual(tel["compile_failures"], "0", tel)
                    self.assertIsNone(isa)

                    # Wave 18C default-ON (FC unset): the type guard still fails closed pre-dlopen.
                    r_def = compile_cs(fx, fc_spec="gain=0.5", dylib=Path(missing))
                    self.assertNotEqual(r_def.returncode, 0)
                    st_def, tel_def, _ = parse_compute(r_def.stdout + r_def.stderr)
                    self.assertEqual(st_def["rc"], "-6", st_def)
                    self.assertEqual(st_def.get("diag"), want, st_def)
                    self.assertEqual(tel_def["dlopen_ok"], "0", tel_def)

                    # FC=0 kill-switch alone: pre-dlopen refusal (never the type guard).
                    r_fc0 = compile_cs(fx, fc_spec="gain=0.5",
                                       env_extra={"NVMTL_AIR_COMPILER_FC": "0"},
                                       dylib=Path(missing))
                    self.assertNotEqual(r_fc0.returncode, 0)
                    st_fc0, tel_fc0, _ = parse_compute(r_fc0.stdout + r_fc0.stderr)
                    self.assertEqual(st_fc0["rc"], "-6", st_fc0)
                    self.assertEqual(
                        st_fc0.get("diag"),
                        "AIR function constants are not supported at runtime (fail closed)", st_fc0)
                    self.assertEqual(tel_fc0["dlopen_ok"], "0", tel_fc0)

    def test_probe_fc_matrix_opt_in_contract_and_compile(self) -> None:
        src = read(PROBE_SRC)
        for tok in (
            '"fc_matrix"', "kSceneFcMatrix", "kProbeOptInSceneMeta", "probe_scene_is_opt_in",
            "w17_vs_fc_matrix", "w17_fs_fc_matrix",
            "kFcMatrixVsEnable [[function_constant(4)]]",
            "kFcMatrixVsScale [[function_constant(5)]]",
            "kFcMatrixPsGain [[function_constant(6)]]",
            "kFcMatrixPsTint [[function_constant(7)]]",
            "is_function_constant_defined(kFcMatrixVsEnable)",
            "is_function_constant_defined(kFcMatrixVsScale)",
            "is_function_constant_defined(kFcMatrixPsGain)",
            "is_function_constant_defined(kFcMatrixPsTint)",
            "MTLDataTypeBool", "MTLDataTypeInt", "MTLDataTypeFloat", "MTLDataTypeFloat4",
            "exp_fc_matrix", "run_scene_fc_matrix",
        ):
            self.assertIn(tok, src, tok)
        # Existing 10 default scene metadata entries stay unchanged.
        m = re.search(r"static const probe_scene_meta kProbeSceneMeta\[\] = \{(.*?)\};", src, re.S)
        self.assertIsNotNone(m)
        assert m is not None
        self.assertEqual(m.group(1).count("{ kScene"), 10)
        self.assertNotIn("kSceneFcMatrix", m.group(1))

        if not shutil.which("xcrun"):
            self.skipTest("xcrun not available to compile the probe offline")
        with tempfile.TemporaryDirectory(prefix="w18b-probe-") as td:
            exe = Path(td) / "probe"
            comp = subprocess.run(nice_argv([
                "xcrun", "clang", "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Werror",
                "-framework", "Metal", "-framework", "Foundation", str(PROBE_SRC), "-o", str(exe),
            ]), capture_output=True, text=True, timeout=300, cwd=str(ROOT))
            if comp.returncode != 0 and "unable to find utility" in comp.stderr:
                self.skipTest("xcrun clang/Metal SDK unavailable")
            self.assertEqual(comp.returncode, 0, f"probe compile failed: {comp.stderr[:1500]}")

            def run(*args: str, env=None):
                return subprocess.run(nice_argv([str(exe), *args]), cwd=str(ROOT),
                                      capture_output=True, text=True, timeout=60,
                                      env=env if env is not None else clean_env())

            st = run("--self-test")
            self.assertEqual(st.returncode, 0, st.stdout + st.stderr)
            self.assertIn("MODE=self-test gpu_calls=0 state=ok", st.stdout)
            vs = run("--validate-source")
            self.assertEqual(vs.returncode, 0, vs.stdout + vs.stderr)
            self.assertIn("MODE=validate-source gpu_calls=0 state=ok", vs.stdout)
            dr = run("--dry-run")
            self.assertEqual(dr.returncode, 0)
            self.assertEqual(dr.stdout.count("plan: scene="), 10)
            self.assertNotIn("plan: scene=fc_matrix", dr.stdout)
            dr_all = run("--dry-run", "--scene", "all")
            self.assertEqual(dr_all.stdout.count("plan: scene="), 10)
            self.assertNotIn("plan: scene=fc_matrix", dr_all.stdout)
            dr_fcm = run("--dry-run", "--scene", "fc_matrix")
            self.assertEqual(dr_fcm.returncode, 0, dr_fcm.stdout + dr_fcm.stderr)
            self.assertEqual(dr_fcm.stdout.count("plan: scene="), 1)
            self.assertIn("plan: scene=fc_matrix", dr_fcm.stdout)
            self.assertIn("requires=NVMTL_AIR_COMPILER_FC=1", dr_fcm.stdout)

    def test_doc_and_privacy(self) -> None:
        self.assertTrue(DOC.is_file(), "docs/wave18b-fc-readiness.md must exist")
        doc = read(DOC)
        for tok in (
            "Wave 18B", "Item 272", "NVMTL_AIR_COMPILER_FC", "default-OFF", "FC=0",
            "G1", "G2", "parity", "double", "struct", "array", "matrix", "air.static_init",
            "fc_matrix", "GO", "NO-GO", "kKextBuild=36", "fail-closed",
            "phase18_gfx_vs_fc_types.ll", "phase18_gfx_ps_fc_defined.ll",
            "phase18_compute_fc_types.ll", "air_nir_frontend.c",
        ):
            self.assertIn(tok, doc, f"docs/wave18b-fc-readiness.md missing {tok!r}")
        forbidden = [
            re.compile("/" + "Users/(?!" + "Shared/)"),
            re.compile("Library/Caches/" + "nvmtl"),
            re.compile("_ZN5" + "metal"),
            re.compile("@" + "_Z[A-Za-z0-9_]{12,}"),
        ]
        targets = [LOADER_C, LOADER_H, G1_RUNTIME_C, DOC, PROBE_SRC, Path(__file__)]
        targets += [FIXTURES / n for n, _, _ in BAD_FC_FIXTURES]
        targets += [FIXTURES / n for n in (
            "phase18_gfx_vs_fc_types.ll", "phase18_gfx_ps_fc_types.ll",
            "phase18_gfx_ps_fc_multi.ll", "phase18_gfx_ps_fc_defined.ll",
            "phase18_compute_fc_types.ll",
        )]
        for p in targets:
            txt = read(p)
            for pat in forbidden:
                self.assertIsNone(pat.search(txt), f"privacy violation {pat.pattern!r} in {p}")


class Wave18BFCRealDylibTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.dylib = available_dylib()
        if cls.dylib is None:
            raise unittest.SkipTest("no libnullarc_air_nir.dylib available")

    def test_vs_and_ps_scalar_vector_type_matrix(self) -> None:
        for fx_name, stage in (("phase18_gfx_vs_fc_types.ll", "vertex"),
                               ("phase18_gfx_ps_fc_types.ll", "fragment")):
            fx = FIXTURES / fx_name
            with self.subTest(fixture=fx_name):
                r_str = compile_gfx(fx, stage, fc_spec=TYPES_SPEC,
                                    env_extra={"NVMTL_AIR_COMPILER_FC": "1"}, dylib=self.dylib)
                r_metal = compile_gfx(fx, stage, fc_metal=TYPES_METAL,
                                      env_extra={"NVMTL_AIR_COMPILER_FC": "1"}, dylib=self.dylib)
                for r in (r_str, r_metal):
                    self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                st_s, tel_s, isa_s = parse_gfx(r_str.stdout + r_str.stderr)
                st_m, tel_m, isa_m = parse_gfx(r_metal.stdout + r_metal.stderr)
                self.assertEqual(st_s["rc"], "0", st_s)
                self.assertEqual(st_m["rc"], "0", st_m)
                self.assertEqual(tel_s["graphics_hits"], "1", tel_s)
                self.assertEqual(tel_m["graphics_hits"], "1", tel_m)
                self.assertEqual(tel_s["graphics_compile_failures"], "0", tel_s)
                self.assertTrue(isa_s and isa_s[-1] == 0xBFB00000)
                self.assertEqual(isa_s, isa_m, "typed Metal FC marshal must match string spec ISA")

                # Mutating any one of the seven scalar/vector FCs must change the specialized ISA.
                mutations = {
                    "bool": TYPES_SPEC.replace("enable=true", "enable=false"),
                    "int32": TYPES_SPEC.replace("count=3", "count=4"),
                    "uint32": TYPES_SPEC.replace("mask=7", "mask=9"),
                    "float": TYPES_SPEC.replace("scale=1.5", "scale=2.5"),
                    "half": TYPES_SPEC.replace("gain=0.5", "gain=1.5"),
                    "float2": TYPES_SPEC.replace("offset=1.0,2.0", "offset=2.0,3.0"),
                    "float4": TYPES_SPEC.replace("tint=0.25,0.5,0.75,1.0", "tint=0.5,0.5,0.5,1.0"),
                }
                for label, spec in mutations.items():
                    self.assertNotEqual(spec, TYPES_SPEC, label)
                    r_mut = compile_gfx(fx, stage, fc_spec=spec,
                                        env_extra={"NVMTL_AIR_COMPILER_FC": "1"}, dylib=self.dylib)
                    self.assertEqual(r_mut.returncode, 0, f"{label}: {r_mut.stdout}\n{r_mut.stderr}")
                    _, _, isa_mut = parse_gfx(r_mut.stdout + r_mut.stderr)
                    self.assertNotEqual(isa_mut, isa_s, f"{label}: FC mutation must change ISA")

                # Omitting any required FC fails closed.
                r_miss = compile_gfx(fx, stage, fc_spec="enable=true",
                                     env_extra={"NVMTL_AIR_COMPILER_FC": "1"}, dylib=self.dylib)
                self.assertNotEqual(r_miss.returncode, 0, r_miss.stdout + r_miss.stderr)
                st_miss, tel_miss, isa_miss = parse_gfx(r_miss.stdout + r_miss.stderr)
                self.assertEqual(st_miss["rc"], "-6", st_miss)
                self.assertIn("is required but not specialized", st_miss.get("diag", ""), st_miss)
                self.assertEqual(tel_miss["graphics_compile_failures"], "0", tel_miss)
                self.assertIsNone(isa_miss)

        # G2 bridge entry point (NVMTL_RENDER_G2_AIR_NIR=1) on the PS type matrix.
        r_g2 = compile_gfx(FIXTURES / "phase18_gfx_ps_fc_types.ll", "fragment", fc_spec=TYPES_SPEC,
                           env_extra={"NVMTL_RENDER_G2_AIR_NIR": "1", "NVMTL_AIR_COMPILER_FC": "1"},
                           g2=True, dylib=self.dylib)
        self.assertEqual(r_g2.returncode, 0, r_g2.stdout + r_g2.stderr)
        st_g2, tel_g2, isa_g2 = parse_gfx(r_g2.stdout + r_g2.stderr)
        self.assertEqual(st_g2["rc"], "0", st_g2)
        self.assertEqual(tel_g2["graphics_hits"], "1", tel_g2)
        self.assertTrue(isa_g2 and isa_g2[-1] == 0xBFB00000)

    def test_multi_fc_module(self) -> None:
        fx = FIXTURES / "phase18_gfx_ps_fc_multi.ll"
        env_fc = {"NVMTL_AIR_COMPILER_FC": "1"}

        def run_spec(spec):
            return compile_gfx(fx, "fragment", fc_spec=spec, env_extra=env_fc, dylib=self.dylib)

        r_full = run_spec("enable=true;scale=2.0;bias=3;tint=0.25,0.5,0.75,1.0")
        r_req = run_spec("enable=true;scale=2.0")
        r_req_zero = run_spec("enable=true;scale=2.0;bias=0;tint=0.0,0.0,0.0,0.0")
        r_val = run_spec("enable=true;scale=3.5;bias=3;tint=0.25,0.5,0.75,1.0")
        for r in (r_full, r_req, r_req_zero, r_val):
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        _, tel_full, isa_full = parse_gfx(r_full.stdout + r_full.stderr)
        _, _, isa_req = parse_gfx(r_req.stdout + r_req.stderr)
        _, _, isa_zero = parse_gfx(r_req_zero.stdout + r_req_zero.stderr)
        _, _, isa_val = parse_gfx(r_val.stdout + r_val.stderr)
        self.assertEqual(tel_full["graphics_hits"], "1", tel_full)
        self.assertEqual(isa_req, isa_zero,
                         "omitted optional FCs must fold identically to explicit zero/false")
        self.assertNotEqual(isa_full, isa_req, "defined optional FCs must change specialized ISA")
        self.assertNotEqual(isa_val, isa_full, "required FC value change must change specialized ISA")

        # Missing required bool -> fail closed; missing required float -> fail closed.
        for spec in ("scale=2.0", "enable=true"):
            r_bad = run_spec(spec)
            self.assertNotEqual(r_bad.returncode, 0, r_bad.stdout + r_bad.stderr)
            st, tel, isa = parse_gfx(r_bad.stdout + r_bad.stderr)
            self.assertEqual(st["rc"], "-6", st)
            self.assertIn("is required but not specialized", st.get("diag", ""), st)
            self.assertEqual(tel["graphics_compile_failures"], "0", tel)
            self.assertIsNone(isa)

    def test_is_function_constant_defined_matrix(self) -> None:
        fx = FIXTURES / "phase18_gfx_ps_fc_defined.ll"
        env_fc = {"NVMTL_AIR_COMPILER_FC": "1"}

        def run_spec(spec):
            return compile_gfx(fx, "fragment", fc_spec=spec, env_extra=env_fc, dylib=self.dylib)

        # Required defined=true, optional defined=true (value 0.5).
        r_a = run_spec("req=true;opt=0.5")
        # Required defined=true, optional defined=true with explicit zero (still defined=true).
        r_b = run_spec("req=true;opt=0.0")
        # Required defined=true, optional defined=false (omitted -> deterministic zero).
        r_c = run_spec("req=true")
        r_c2 = run_spec("req=true")
        # Required value false (still defined=true), optional defined=true.
        r_d = run_spec("req=false;opt=0.5")
        for r in (r_a, r_b, r_c, r_c2, r_d):
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        isas = {}
        for label, r in (("a", r_a), ("b", r_b), ("c", r_c), ("c2", r_c2), ("d", r_d)):
            st, tel, isa = parse_gfx(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "0", st)
            self.assertEqual(tel["graphics_hits"], "1", tel)
            self.assertTrue(isa and isa[-1] == 0xBFB00000)
            isas[label] = isa
        self.assertEqual(isas["c"], isas["c2"], "omitted optional FC must be deterministic")
        self.assertNotEqual(isas["a"], isas["b"],
                            "defined optional zero vs defined optional 0.5 must differ")
        self.assertNotEqual(isas["b"], isas["c"],
                            "optional defined=true (zero) vs defined=false (omitted) must differ")
        self.assertNotEqual(isas["a"], isas["d"], "required bool value must change ISA")

        # Required defined=false (omitted) fails closed on the is_function_constant_defined query.
        for spec in ("opt=0.5", None):
            r_bad = compile_gfx(fx, "fragment", fc_spec=spec, env_extra=env_fc, dylib=self.dylib)
            self.assertNotEqual(r_bad.returncode, 0, r_bad.stdout + r_bad.stderr)
            st, tel, isa = parse_gfx(r_bad.stdout + r_bad.stderr)
            self.assertEqual(st["rc"], "-6", st)
            self.assertIn("is required but not specialized", st.get("diag", ""), st)
            self.assertEqual(tel["graphics_compile_failures"], "0", tel)
            self.assertIsNone(isa)

    def test_compute_fc_compile_path_and_gate_override(self) -> None:
        fx = FIXTURES / "phase18_compute_fc_types.ll"
        r = compile_cs(fx, fc_metal=TYPES_METAL,
                       env_extra={"NVMTL_AIR_COMPILER_FC": "1"}, dylib=self.dylib)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_compute(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(st["layout_valid"], "1", st)
        self.assertEqual(st["ib_checks_ok"], "1", st)
        self.assertEqual(tel["hits"], "1", tel)
        self.assertEqual(tel["compile_failures"], "0", tel)
        self.assertTrue(isa and isa[-1] == 0xBFB00000)

        # PHASE15=1 master switch admits the compute FC module; FC=0 overrides it pre-dlopen.
        r_p15 = compile_cs(fx, fc_spec=TYPES_SPEC,
                           env_extra={"NVMTL_AIR_COMPILER_PHASE15": "1"}, dylib=self.dylib)
        self.assertEqual(r_p15.returncode, 0, r_p15.stdout + r_p15.stderr)
        _, _, isa_p15 = parse_compute(r_p15.stdout + r_p15.stderr)
        self.assertEqual(isa_p15, isa)

        for env_extra, want_diag in (
            ({"NVMTL_AIR_COMPILER_PHASE15": "1", "NVMTL_AIR_COMPILER_FC": "0"},
             "AIR function constants are not supported at runtime (fail closed)"),
            ({"NVMTL_AIR_COMPILER_FC": "true"},
             "AIR function constants are not supported at runtime (fail closed)"),
            ({"NVMTL_AIR_COMPILER_PHASE15": "0", "NVMTL_AIR_COMPILER_FC": "1"}, None),
        ):
            if want_diag is None:
                # PHASE15=0 + FC=1: granular "1" wins, compiles.
                r_ok = compile_cs(fx, fc_spec=TYPES_SPEC, env_extra=env_extra, dylib=self.dylib)
                self.assertEqual(r_ok.returncode, 0, r_ok.stdout + r_ok.stderr)
                continue
            r_bad = compile_cs(fx, fc_spec=TYPES_SPEC, env_extra=env_extra, dylib=self.dylib)
            self.assertNotEqual(r_bad.returncode, 0, r_bad.stdout + r_bad.stderr)
            st_b, tel_b, isa_b = parse_compute(r_bad.stdout + r_bad.stderr)
            self.assertEqual(st_b["rc"], "-6", st_b)
            self.assertEqual(st_b.get("diag"), want_diag, st_b)
            self.assertEqual(tel_b["dlopen_ok"], "0", tel_b)
            self.assertIsNone(isa_b)

        # Wave 18C default-ON (no FC/PHASE15 env): compiles to the same ISA as FC=1.
        r_on = compile_cs(fx, fc_spec=TYPES_SPEC, dylib=self.dylib)
        self.assertEqual(r_on.returncode, 0, r_on.stdout + r_on.stderr)
        st_on, tel_on, isa_on = parse_compute(r_on.stdout + r_on.stderr)
        self.assertEqual(st_on["rc"], "0", st_on)
        self.assertEqual(tel_on["hits"], "1", tel_on)
        self.assertEqual(isa_on, isa)

        # Exact FC=0 kill-switch alone fails closed before dlopen.
        r_fc0 = compile_cs(fx, fc_spec=TYPES_SPEC, env_extra={"NVMTL_AIR_COMPILER_FC": "0"},
                           dylib=self.dylib)
        self.assertNotEqual(r_fc0.returncode, 0, r_fc0.stdout + r_fc0.stderr)
        st_fc0, tel_fc0, _ = parse_compute(r_fc0.stdout + r_fc0.stderr)
        self.assertEqual(st_fc0["rc"], "-6", st_fc0)
        self.assertEqual(st_fc0.get("diag"),
                         "AIR function constants are not supported at runtime (fail closed)", st_fc0)
        self.assertEqual(tel_fc0["dlopen_ok"], "0", tel_fc0)

        # Distinct FC values produce distinct compute ISA (existing phase14 bool+float fixture).
        fx14 = FIXTURES / "phase14_funcconst_fold.ll"
        r_a = compile_cs(fx14, fc_metal="0:53:1,1:3:2.5",
                         env_extra={"NVMTL_AIR_COMPILER_FC": "1"}, dylib=self.dylib)
        r_b = compile_cs(fx14, fc_metal="0:53:1,1:3:-1.5",
                         env_extra={"NVMTL_AIR_COMPILER_FC": "1"}, dylib=self.dylib)
        r_c = compile_cs(fx14, fc_metal="0:53:1",
                         env_extra={"NVMTL_AIR_COMPILER_FC": "1"}, dylib=self.dylib)
        for rr in (r_a, r_b, r_c):
            self.assertEqual(rr.returncode, 0, rr.stdout + rr.stderr)
        _, _, isa_a = parse_compute(r_a.stdout + r_a.stderr)
        _, _, isa_b = parse_compute(r_b.stdout + r_b.stderr)
        _, _, isa_c = parse_compute(r_c.stdout + r_c.stderr)
        self.assertNotEqual(isa_a, isa_b)
        self.assertNotEqual(isa_a, isa_c)

    def test_unsupported_fc_types_fail_closed_with_real_dylib(self) -> None:
        for fx_name, fc_type, kind in BAD_FC_FIXTURES:
            fx = FIXTURES / fx_name
            want = f"AIR function constant type '{fc_type}' is not supported at runtime (fail closed)"
            with self.subTest(fixture=fx_name):
                if kind == "fragment":
                    r = compile_gfx(fx, "fragment", fc_spec="gain=0.5",
                                    env_extra={"NVMTL_AIR_COMPILER_FC": "1"}, dylib=self.dylib)
                    self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
                    st, tel, isa = parse_gfx(r.stdout + r.stderr)
                    self.assertEqual(st["rc"], "-6", st)
                    self.assertEqual(st["reason_name"], "unsupported_feature", st)
                    self.assertEqual(st.get("diag"), want, st)
                    self.assertEqual(tel["dlopen_ok"], "0", tel)
                    self.assertEqual(tel["graphics_unsupported_fallbacks"], "1", tel)
                    self.assertEqual(tel["graphics_compile_failures"], "0", tel)
                    self.assertEqual(tel["graphics_hits"], "0", tel)
                    self.assertIsNone(isa)
                else:
                    r = compile_cs(fx, fc_spec="gain=0.5",
                                   env_extra={"NVMTL_AIR_COMPILER_FC": "1"}, dylib=self.dylib)
                    self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
                    st, tel, isa = parse_compute(r.stdout + r.stderr)
                    self.assertEqual(st["rc"], "-6", st)
                    self.assertEqual(st.get("diag"), want, st)
                    self.assertEqual(tel["dlopen_ok"], "0", tel)
                    self.assertEqual(tel["unsupported_fallbacks"], "1", tel)
                    self.assertEqual(tel["compile_failures"], "0", tel)
                    self.assertIsNone(isa)

        # MTLDataTypeStruct(1)/Array(2)/Matrix(7) fail closed in the Metal marshal layer before compile.
        good_ps = FIXTURES / "phase18_gfx_ps_fc.ll"
        for dt in (1, 2, 7, 15, 58, 121):
            r = compile_gfx(good_ps, "fragment", fc_metal=f"0:{dt}:1",
                            env_extra={"NVMTL_AIR_COMPILER_FC": "1"}, dylib=self.dylib)
            self.assertNotEqual(r.returncode, 0, (dt, r.stdout, r.stderr))
            st, _, _ = parse_gfx(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "-6", (dt, st))
            self.assertIn("unsupported Metal MTLDataType (fail closed)", st.get("diag", ""), (dt, st))

    def test_isa_cache_key_distinctness_end_to_end(self) -> None:
        fx = FIXTURES / "phase18_gfx_ps_fc_multi.ll"
        with tempfile.TemporaryDirectory(prefix="w18b-fc-cache-") as td:
            cdir = Path(td) / "isa"
            env = gfx_env({"NVMTL_AIR_COMPILER_FC": "1", "NVMTL_AIR_NIR_CACHE": "1",
                           "NVMTL_AIR_NIR_CACHE_DIR": str(cdir)}, dylib=self.dylib)

            def run_spec(spec):
                r = run_loader(["--compile-graphics", str(fx), "fragment", "--dump-isa",
                                "--fc-spec=" + spec], env)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                st, tel, isa = parse_gfx(r.stdout + r.stderr)
                self.assertEqual(st["rc"], "0", st)
                return tel, isa

            tel_a1, isa_a = run_spec("enable=true;scale=2.0")
            self.assertEqual((tel_a1["cache_misses"], tel_a1["cache_stores"], tel_a1["cache_hits"]),
                             ("1", "1", "0"), tel_a1)
            tel_a2, isa_a2 = run_spec("enable=true;scale=2.0")
            self.assertEqual((tel_a2["cache_misses"], tel_a2["cache_stores"], tel_a2["cache_hits"]),
                             ("0", "0", "1"), tel_a2)
            self.assertEqual(isa_a, isa_a2, "warm FC cache hit must return identical ISA")

            # Different FC value -> distinct entry.
            tel_b, isa_b = run_spec("enable=true;scale=3.0")
            self.assertEqual((tel_b["cache_misses"], tel_b["cache_stores"], tel_b["cache_hits"]),
                             ("1", "1", "0"), tel_b)
            self.assertNotEqual(isa_a, isa_b)
            # Different FC index set (add optional bias) -> distinct entry even with value 0.
            tel_c, isa_c = run_spec("enable=true;scale=2.0;bias=0")
            self.assertEqual((tel_c["cache_misses"], tel_c["cache_stores"], tel_c["cache_hits"]),
                             ("1", "1", "0"), tel_c)
            self.assertEqual(isa_a, isa_c, "explicit zero optional FC folds to same ISA")
            # Different FC type at the same index (bias int vs float spec? same index set, different value)
            tel_d, _ = run_spec("enable=true;scale=2.0;bias=4")
            self.assertEqual((tel_d["cache_misses"], tel_d["cache_stores"], tel_d["cache_hits"]),
                             ("1", "1", "0"), tel_d)
            # Re-hit the first entry.
            tel_a3, _ = run_spec("enable=true;scale=2.0")
            self.assertEqual((tel_a3["cache_misses"], tel_a3["cache_stores"], tel_a3["cache_hits"]),
                             ("0", "0", "1"), tel_a3)
            entries = list(cdir.glob("*.nmisa"))
            self.assertGreaterEqual(len(entries), 4, entries)

        # Compute path cache-key distinctness across FC values.
        fx_cs = FIXTURES / "phase14_funcconst_fold.ll"
        with tempfile.TemporaryDirectory(prefix="w18b-fc-cache-cs-") as td:
            cdir = Path(td) / "isa"
            env = compute_env({"NVMTL_AIR_COMPILER_FC": "1", "NVMTL_AIR_NIR_CACHE": "1",
                               "NVMTL_AIR_NIR_CACHE_DIR": str(cdir)}, dylib=self.dylib)
            for val in ("2.5", "-1.5"):
                r = run_loader(["--compile", str(fx_cs), "16", "16", "1", "--dump-isa",
                                "--fc-metal=0:53:1,1:3:" + val], env)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            entries = list(cdir.glob("*.nmisa"))
            self.assertGreaterEqual(len(entries), 2, entries)


if __name__ == "__main__":
    unittest.main(verbosity=2)
