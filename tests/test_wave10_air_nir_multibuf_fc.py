#!/usr/bin/env python3
# NullMoth NVIDIA driver for macOS
# Copyright (c) 2026 NullMoth Systems.
# SPDX-License-Identifier: MIT
"""Wave 10 W10-NM3 (Item 233) offline acceptance: Stage 3 AIR -> NIR multi-buffer / inline-scalar /
multi-texture graphics bridge + Metal function-constant persistent ISA cache wiring.

Always-on (no Mesa required):
  * Source/contract checks for the GFX11 graphics binding layout contract (nvmtl_air_nir_gfx_layout.{h,c}),
    the pure Metal function-constant encoder (nvmtl_air_nir_fc_encode.{h,c}), the loader cache-key folding and
    the MTLFunctionConstantValues -> NVMTLFunction/_airFcSpecs wiring.
  * Exact 6 exported symbols / exact 3 /usr/lib dependencies on the prebuilt libnullarc_air_nir.dylib.
  * ASan/UBSan test_air_nir_loader unit suite including the new layout/FC/cache-key checks.
  * Real-dylib compile of the new MIT fixtures: multi-buffer + inline scalar + dual-texture PS, multi-buffer VS,
    an argument-table PS (8 buffers + scalar) and function-constant compute/graphics specialization.
  * Persistent disk ISA cache separation: same AIR + different FC values -> distinct entries; repeated FC ->
    warm cache HIT.
  * kKextBuild == 36; Makefile / offline-CI / build.sh wiring; zero privacy violations.

With MESA_DIR/MESA_BUILD set a fresh dylib is built into build/stage3_wave10 and the same suite runs against it.

Strictly offline: no --live, no Metal/GPU submission, no IOKit, no system mutation.
"""
from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src" / "nmplugin"
POC = ROOT / "tools" / "stage3_air_nir_poc"
FIXTURES = ROOT / "tests" / "fixtures" / "stage3_air_nir"
LEGACY_FIXTURES = ROOT / "tests" / "fixtures" / "stage3_air"
MAKEFILE = ROOT / "Makefile"
OFFLINE_CI = ROOT / "tools" / "nullarc_offline_ci.py"
BUILD_SH = SRC / "build.sh"
PHX_TABLES = ROOT / "src" / "phxbringup" / "v2" / "PhxV2Tables.h"
DOC = ROOT / "docs" / "WAVE10-NM3-AIR-NIR-MULTIBUF-FC-CACHE.md"

LOADER_H = SRC / "nvmtl_air_nir_loader.h"
LOADER_C = SRC / "nvmtl_air_nir_loader.c"
CACHE_H = SRC / "nvmtl_air_nir_isa_cache.h"
CACHE_C = SRC / "nvmtl_air_nir_isa_cache.c"
GFX_LAYOUT_H = SRC / "nvmtl_air_nir_gfx_layout.h"
GFX_LAYOUT_C = SRC / "nvmtl_air_nir_gfx_layout.c"
FC_ENCODE_H = SRC / "nvmtl_air_nir_fc_encode.h"
FC_ENCODE_C = SRC / "nvmtl_air_nir_fc_encode.c"
OBJ_H = SRC / "NVMTLObjects.h"
OBJ_M = SRC / "NVMTLObjects.m"
LOADER_TEST_C = ROOT / "tests" / "test_air_nir_loader.c"
LOADER_BIN = ROOT / "build" / "tests" / "test_air_nir_loader"
PREBUILT_DYLIB = POC / "libnullarc_air_nir.dylib"
LIVE_DYLIB = Path("/Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib")
ENV_DYLIB = os.environ.get("NVMTL_AIR_NIR_DYLIB", "")
MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")


def fixture_path(name: str) -> Path:
    for base in (FIXTURES, LEGACY_FIXTURES):
        cand = base / name
        if cand.is_file():
            return cand
    return FIXTURES / name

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


def nice_argv(argv):
    return (["nice", "-n", "15"] + list(argv)) if shutil.which("nice") else list(argv)


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith("NVMTL_") and not k.startswith("NULLARC_AIR_")
           and k not in ("AIR_NIR_DUMP_NIR", "AIR_SCAN_VERBOSE", "ASAN_OPTIONS")}
    if extra:
        env.update(extra)
    return env


def ensure_loader_bin() -> Path:
    sources = [LOADER_TEST_C, LOADER_C, LOADER_H, SRC / "nvmtl_air_nir_abi.h",
               SRC / "nvmtl_pm4_compute.c", SRC / "nvmtl_native_compute.c",
               GFX_LAYOUT_H, GFX_LAYOUT_C, FC_ENCODE_H, FC_ENCODE_C]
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


def dylib_abi(dylib: Path):
    nm = subprocess.run(nice_argv(["nm", "-gU", str(dylib)]), capture_output=True, text=True, timeout=120)
    ot = subprocess.run(nice_argv(["otool", "-L", str(dylib)]), capture_output=True, text=True, timeout=120)
    if nm.returncode != 0 or ot.returncode != 0:
        return None, None
    syms = {line.split()[-1] for line in nm.stdout.splitlines() if line.split()}
    deps = set()
    other = []
    for line in ot.stdout.splitlines()[1:]:
        line = line.strip()
        if not line:
            continue
        path = line.split()[0]
        if path.startswith("@rpath/"):
            continue
        other.append(path)
        if path.startswith("/usr/lib/"):
            deps.add(Path(path).name)
    return syms, (deps, other)


def maybe_build_dylib():
    if not (MESA_DIR and MESA_BUILD):
        return None
    out = ROOT / "build" / "stage3_wave10" / "libnullarc_air_nir.dylib"
    out.parent.mkdir(parents=True, exist_ok=True)
    env = clean_env({"MESA_DIR": MESA_DIR, "MESA_BUILD": MESA_BUILD})
    r = subprocess.run(nice_argv(["sh", str(POC / "build_dylib.sh"), str(out)]), cwd=str(ROOT),
                       capture_output=True, text=True, timeout=1800, env=env)
    if r.returncode != 0 or not out.is_file():
        return None
    return out


def available_dylib():
    if ENV_DYLIB and Path(ENV_DYLIB).is_file():
        return Path(ENV_DYLIB)
    fresh = maybe_build_dylib()
    if fresh:
        return fresh
    if PREBUILT_DYLIB.is_file():
        return PREBUILT_DYLIB
    if LIVE_DYLIB.is_file():
        return LIVE_DYLIB
    return None


def _same_path(a: Path, b: Path) -> bool:
    try:
        return os.path.samefile(a, b)
    except OSError:
        return os.path.abspath(str(a)) == os.path.abspath(str(b))


def dylib_is_w11_candidate(dylib: Path) -> bool:
    if os.environ.get("NVMTL_TEST_REQUIRE_W11_DYLIB") == "1":
        return True
    if LIVE_DYLIB.is_file() and _same_path(dylib, LIVE_DYLIB):
        return False
    if ENV_DYLIB and Path(ENV_DYLIB).is_file() and _same_path(dylib, Path(ENV_DYLIB)):
        return True
    if MESA_DIR and MESA_BUILD:
        return True
    return False


class Wave10ContractTests(unittest.TestCase):
    def test_source_contract(self):
        self.assertTrue(GFX_LAYOUT_H.is_file())
        self.assertTrue(GFX_LAYOUT_C.is_file())
        self.assertTrue(FC_ENCODE_H.is_file())
        self.assertTrue(FC_ENCODE_C.is_file())
        gh = read(GFX_LAYOUT_H)
        for tok in ("nvmtl_air_nir_gfx_layout_validate", "nvmtl_air_nir_gfx_layout_limits",
                    "nvmtl_air_nir_gfx_layout_info", "NVMTL_AIR_NIR_GFX_MAX_BUFFERS",
                    "nvmtl_air_nir_gfx_layout_check_split_pws_fence",
                    "nvmtl_air_nir_gfx_layout_check_ge_pc_alloc"):
            self.assertIn(tok, gh, tok)
        gc = read(GFX_LAYOUT_C)
        for tok in ("direct USER_DATA layout has SGPR holes", "argument-table", "SPI_BARYC_CNTL",
                    "KILL_ENABLE", "GE_PC_ALLOC", "ring_offsets prefix"):
            self.assertIn(tok, gc, tok)
        fh = read(FC_ENCODE_H)
        for tok in ("nvmtl_air_nir_fc_entry", "nvmtl_air_nir_fc_encode",
                    "nvmtl_air_nir_fc_specs_canonicalize", "NVMTL_AIR_NIR_FC_SPEC_STR_MAX"):
            self.assertIn(tok, fh, tok)
        fc = read(FC_ENCODE_C)
        for tok in ("Dedup/override", "FC1", "nvmtl_isa_sha256_bytes"):
            self.assertIn(tok, fc, tok)

        lh = read(LOADER_H)
        for tok in ("nvmtl_air_nir_gfx_binding_limits_from_opts", "max_buffers", "max_scalars",
                    "max_texture_slots"):
            self.assertIn(tok, lh, tok)
        lc = read(LOADER_C)
        for tok in ("nvmtl_air_nir_gfx_layout_validate", "cache_gfx_bind",
                    "NVMTL_AIR_NIR_CACHE_GFX_BIND_PACK", "nvmtl_air_nir_fc_encode"):
            self.assertIn(tok, lc, tok)
        ch = read(CACHE_H)
        for tok in ("gfx_binding_opts", "NVMTL_AIR_NIR_CACHE_GFX_BIND_PACK",
                    "NVMTL_AIR_NIR_CACHE_FLAG_GFX_BIND_SHIFT"):
            self.assertIn(tok, ch, tok)

        oh = read(OBJ_H)
        for tok in ("_airFcSpecs", "_airFcSpecStr", "_airFcHash",
                    "nvmtl_function_air_nir_compile_graphics"):
            self.assertIn(tok, oh, tok)
        om = read(OBJ_M)
        for tok in ("nvmtl_air_nir_fc_encode", "nvmtl_air_nir_fc_marshal_metal",
                    "nvmtl_air_nir_compile_graphics_ex", "nvmtl_air_nir_compile_graphics_g2_ex",
                    "stage3_fc_optin", "_airFcSpecStr"):
            self.assertIn(tok, om, tok)

        bs = read(BUILD_SH)
        for tok in ("nvmtl_air_nir_gfx_layout", "nvmtl_air_nir_fc_encode",
                    "NVMTL_AIR_NIR_GFX_LAYOUT_EXTERNAL", "NVMTL_AIR_NIR_FC_ENCODE_EXTERNAL"):
            self.assertIn(tok, bs, tok)
        mk = read(MAKEFILE)
        self.assertIn("test-wave10-air-nir-multibuf-fc", mk)
        self.assertIn("check-wave10-air-nir-multibuf-fc", mk)
        ci = read(OFFLINE_CI)
        self.assertIn("wave10-air-nir-multibuf-fc", ci)
        m = re.search(r"kKextBuild\s*=\s*(\d+)", read(PHX_TABLES))
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "36")
        self.assertTrue(DOC.is_file())
        # Wave 11 W11-NM3: all Wave 10 + Wave 11 MIT fixtures exist and air_nir_frontend.c
        # gates ps_uses_frag_coord on !m->is_arg_unused.
        for fname in (
            "compute_fc_scale_bias.ll",
            "gfx_vs_multibuf_scalar.ll",
            "gfx_ps_multibuf_scalar_dualtex_fc.ll",
            "gfx_ps_argtable_8buf.ll",
            "gfx_ps_unused_position.ll",
            "gfx_ps_unused_position_tex0buf.ll",
        ):
            fp = fixture_path(fname)
            self.assertTrue(fp.is_file(), f"missing fixture {fp}")
            self.assertIn("SPDX-License-Identifier: MIT", read(fp), fname)
        fe = read(POC / "air_nir_frontend.c")
        self.assertIn("if (!m->is_arg_unused)", fe)
        self.assertIn("sh->ps_uses_frag_coord = true;", fe)

    def test_dylib_exact_six_symbols_three_system_deps(self):
        dylib = available_dylib()
        if dylib is None:
            self.skipTest("no libnullarc_air_nir.dylib available")
        try:
            syms, deps = dylib_abi(dylib)
        except (OSError, subprocess.SubprocessError):
            self.skipTest("nm/otool unavailable")
        if syms is None:
            self.skipTest("nm/otool failed")
        depnames, other = deps
        self.assertEqual(syms, EXPECTED_SYMBOLS, syms)
        self.assertEqual(depnames, ALLOWED_DEPS, depnames)
        self.assertTrue(all(p.startswith("/usr/lib/") for p in other), other)

    def test_loader_unit_suite_passes(self):
        r = run_loader([])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("PASS", r.stdout)
        src = read(LOADER_TEST_C)
        for tok in ("test_wave10_gfx_layout_contract", "test_wave10_fc_encode",
                    "test_wave10_cache_key_separation"):
            self.assertIn(tok, src, tok)

    def test_real_dylib_multibuffer_and_argtable(self):
        dylib = available_dylib()
        if dylib is None:
            self.skipTest("no libnullarc_air_nir.dylib available")
        env = {"NVMTL_AIR_GRAPHICS_COMPILER": "nir", "NVMTL_AIR_NIR_DYLIB": str(dylib),
               "NVMTL_AIR_NIR_CACHE": "0"}

        r = run_loader(["--compile-graphics", str(fixture_path("gfx_vs_multibuf_scalar.ll")),
                        "vertex", "--dump-isa"], env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_gfx(r.stdout)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(st["n_buffers"], "2", st)
        self.assertEqual(st["n_scalars"], "1", st)
        self.assertEqual(st["user_sgprs"], "9", st)
        self.assertEqual(st["attr_ring_sgpr"], "0x5", st)
        self.assertEqual(st["n_textures"], "0", st)
        self.assertTrue(isa and isa[-1] == 0xBFB00000, isa[-3:] if isa else isa)

        r = run_loader(["--compile-graphics", str(fixture_path("gfx_ps_multibuf_scalar_dualtex_fc.ll")),
                        "fragment", "--allow-textures", "--dump-isa",
                        "--fc-metal=0:3:2.5,1:53:1"],
                       dict(env, NVMTL_AIR_COMPILER_PHASE15="1"))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_gfx(r.stdout)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(st["n_buffers"], "2", st)
        self.assertEqual(st["n_scalars"], "1", st)
        self.assertEqual(st["user_sgprs"], "7", st)
        self.assertEqual(st["desc_sgpr"], "0x5", st)
        self.assertEqual(st["n_textures"], "2", st)
        self.assertEqual(st["n_samplers"], "2", st)
        self.assertTrue(isa and isa[-1] == 0xBFB00000, isa[-3:] if isa else isa)

        r = run_loader(["--compile-graphics", str(fixture_path("gfx_ps_argtable_8buf.ll")),
                        "fragment", "--dump-isa"], env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_gfx(r.stdout)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(st["arg_abi"], "1", st)
        self.assertEqual(st["n_buffers"], "8", st)
        self.assertEqual(st["n_scalars"], "1", st)
        self.assertEqual(st["user_sgprs"], "2", st)
        self.assertEqual(st["arg_buffer_bytes"], "72", st)
        self.assertTrue(isa and isa[-1] == 0xBFB00000)

        if dylib_is_w11_candidate(dylib):
            r = run_loader(["--compile-graphics", str(fixture_path("gfx_ps_unused_position.ll")),
                            "fragment", "--dump-isa"], env)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            st, _, isa = parse_gfx(r.stdout)
            self.assertEqual(st["rc"], "0", st)
            self.assertEqual(st["baryc"], "0x00020000", st)
            self.assertEqual(st["ps_in_ena"], "0x00000002", st)
            self.assertEqual(st["n_buffers"], "0", st)
            self.assertTrue(isa and isa[-1] == 0xBFB00000)

            r = run_loader(["--compile-graphics", str(fixture_path("gfx_ps_unused_position_tex0buf.ll")),
                            "fragment", "--allow-textures", "--dump-isa"], env)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            st, _, isa = parse_gfx(r.stdout)
            self.assertEqual(st["rc"], "0", st)
            self.assertEqual(st["baryc"], "0x00020000", st)
            self.assertEqual(st["ps_in_ena"], "0x00000002", st)
            self.assertEqual(st["n_buffers"], "0", st)
            self.assertEqual(st["desc_sgpr"], "0x0", st)
            self.assertEqual(st["user_sgprs"], "2", st)
            self.assertEqual(st["n_textures"], "1", st)
            self.assertEqual(st["n_samplers"], "1", st)
            self.assertTrue(isa and isa[-1] == 0xBFB00000)

    def test_function_constant_isa_separation(self):
        dylib = available_dylib()
        if dylib is None:
            self.skipTest("no libnullarc_air_nir.dylib available")
        genv = {"NVMTL_AIR_GRAPHICS_COMPILER": "nir", "NVMTL_AIR_NIR_DYLIB": str(dylib),
                "NVMTL_AIR_NIR_CACHE": "0", "NVMTL_AIR_COMPILER_PHASE15": "1"}
        cenv = {"NVMTL_COMPUTE_BACKEND": "native", "NVMTL_AIR_COMPILER": "nir",
                "NVMTL_AIR_NIR_DYLIB": str(dylib), "NVMTL_AIR_NIR_CACHE": "0",
                "NVMTL_AIR_COMPILER_FC": "1"}

        r1 = run_loader(["--compile-graphics", str(fixture_path("gfx_ps_multibuf_scalar_dualtex_fc.ll")),
                         "fragment", "--allow-textures", "--dump-isa", "--fc-metal=0:3:0.25,1:53:0"], genv)
        r2 = run_loader(["--compile-graphics", str(fixture_path("gfx_ps_multibuf_scalar_dualtex_fc.ll")),
                         "fragment", "--allow-textures", "--dump-isa", "--fc-metal=0:3:0.75,1:53:1"], genv)
        self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
        self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
        _, _, isa1 = parse_gfx(r1.stdout)
        _, _, isa2 = parse_gfx(r2.stdout)
        self.assertTrue(isa1 and isa1[-1] == 0xBFB00000)
        self.assertTrue(isa2 and isa2[-1] == 0xBFB00000)
        self.assertNotEqual(isa1, isa2, "different PS FC values must compile to distinct GFX11 ISA")

        c1 = run_loader(["--compile", str(fixture_path("compute_fc_scale_bias.ll")), "16", "16", "1",
                         "--dump-isa", "--fc-metal=0:53:1,1:3:2.5"], cenv)
        c2 = run_loader(["--compile", str(fixture_path("compute_fc_scale_bias.ll")), "16", "16", "1",
                         "--dump-isa", "--fc-metal=0:53:1,1:3:-1.5"], cenv)
        self.assertEqual(c1.returncode, 0, c1.stdout + c1.stderr)
        self.assertEqual(c2.returncode, 0, c2.stdout + c2.stderr)
        st1, _, cisa1 = parse_compute(c1.stdout)
        st2, _, cisa2 = parse_compute(c2.stdout)
        self.assertEqual(st1["rc"], "0")
        self.assertEqual(st2["rc"], "0")
        self.assertTrue(cisa1 and cisa1[-1] == 0xBFB00000)
        self.assertTrue(cisa2 and cisa2[-1] == 0xBFB00000)
        self.assertNotEqual(cisa1, cisa2, "different compute FC values must compile to distinct ISA")

    def _cache_sequence(self, args, env):
        with tempfile.TemporaryDirectory() as td:
            cache_dir = Path(td) / "isa-cache"
            e = dict(env, NVMTL_AIR_NIR_CACHE="1", NVMTL_AIR_NIR_CACHE_DIR=str(cache_dir))

            def run(fc):
                return run_loader(args + ["--fc-metal=" + fc], e)

            r = run("0:53:1,1:3:2.5")
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            _, t, _ = parse_compute(r.stdout)
            self.assertEqual((t["cache_misses"], t["cache_stores"], t["cache_hits"]), ("1", "1", "0"), t)
            r = run("0:53:1,1:3:2.5")
            _, t, _ = parse_compute(r.stdout)
            self.assertEqual((t["cache_misses"], t["cache_stores"], t["cache_hits"]), ("0", "0", "1"), t)
            r = run("0:53:1,1:3:-1.5")
            _, t, _ = parse_compute(r.stdout)
            self.assertEqual((t["cache_misses"], t["cache_stores"], t["cache_hits"]), ("1", "1", "0"), t)
            r = run("0:53:1,1:3:-1.5")
            _, t, _ = parse_compute(r.stdout)
            self.assertEqual((t["cache_misses"], t["cache_stores"], t["cache_hits"]), ("0", "0", "1"), t)
            entries = list(cache_dir.glob("*.nmisa"))
            self.assertGreaterEqual(len(entries), 2, entries)

    def test_persistent_cache_separation(self):
        dylib = available_dylib()
        if dylib is None:
            self.skipTest("no libnullarc_air_nir.dylib available")
        cenv = {"NVMTL_COMPUTE_BACKEND": "native", "NVMTL_AIR_COMPILER": "nir",
                "NVMTL_AIR_NIR_DYLIB": str(dylib), "NVMTL_AIR_COMPILER_FC": "1"}
        self._cache_sequence(["--compile", str(fixture_path("compute_fc_scale_bias.ll")), "16", "16", "1"], cenv)

    def test_graphics_persistent_cache_separation(self):
        dylib = available_dylib()
        if dylib is None:
            self.skipTest("no libnullarc_air_nir.dylib available")
        genv = {"NVMTL_AIR_GRAPHICS_COMPILER": "nir", "NVMTL_AIR_NIR_DYLIB": str(dylib),
                "NVMTL_AIR_COMPILER_PHASE15": "1"}
        args = ["--compile-graphics", str(fixture_path("gfx_ps_multibuf_scalar_dualtex_fc.ll")),
                "fragment", "--allow-textures"]
        with tempfile.TemporaryDirectory() as td:
            cache_dir = Path(td) / "isa-cache"
            e = dict(genv, NVMTL_AIR_NIR_CACHE="1", NVMTL_AIR_NIR_CACHE_DIR=str(cache_dir))

            def run(fc):
                return run_loader(args + ["--fc-metal=" + fc], e)

            r = run("0:3:0.25,1:53:0")
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            _, t, _ = parse_gfx(r.stdout)
            self.assertEqual((t["cache_misses"], t["cache_stores"], t["cache_hits"]), ("1", "1", "0"), t)
            r = run("0:3:0.25,1:53:0")
            _, t, _ = parse_gfx(r.stdout)
            self.assertEqual((t["cache_misses"], t["cache_stores"], t["cache_hits"]), ("0", "0", "1"), t)
            r = run("0:3:0.75,1:53:1")
            _, t, _ = parse_gfx(r.stdout)
            self.assertEqual((t["cache_misses"], t["cache_stores"], t["cache_hits"]), ("1", "1", "0"), t)
            r = run("0:3:0.75,1:53:1")
            _, t, _ = parse_gfx(r.stdout)
            self.assertEqual((t["cache_misses"], t["cache_stores"], t["cache_hits"]), ("0", "0", "1"), t)
            self.assertGreaterEqual(len(list(cache_dir.glob("*.nmisa"))), 2)

    def test_privacy_and_doc(self):
        forbidden = [re.compile("/" + "Users/")]
        for p in (GFX_LAYOUT_H, GFX_LAYOUT_C, FC_ENCODE_H, FC_ENCODE_C, LOADER_C, LOADER_H,
                  CACHE_H, CACHE_C, OBJ_M, OBJ_H, DOC, Path(__file__)):
            txt = read(p)
            for pat in forbidden:
                self.assertIsNone(pat.search(txt), f"privacy violation {pat.pattern!r} in {p}")
        cache_marker = re.compile("Library/Caches/" + "nvmtl")
        for p in (GFX_LAYOUT_H, GFX_LAYOUT_C, FC_ENCODE_H, FC_ENCODE_C, DOC, Path(__file__)):
            self.assertIsNone(cache_marker.search(read(p)), f"privacy violation in {p}")
        doc = read(DOC)
        for tok in ("W10-NM3", "multi-buffer", "inline scalar", "multi-texture", "Function Constant",
                    "6 exported symbols", "3 `/usr/lib` dependencies", "kKextBuild", "36",
                    "nvmtl_air_nir_gfx_layout_validate", "nvmtl_air_nir_fc_encode"):
            self.assertIn(tok, doc, tok)


if __name__ == "__main__":
    unittest.main(verbosity=2)
