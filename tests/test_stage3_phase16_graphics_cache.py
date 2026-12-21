#!/usr/bin/env python3
# NullMoth NVIDIA driver for macOS
# Copyright (c) 2026 NullMoth Systems.
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Stage 3 Phase 16 (Wave 7C / P11-2) offline acceptance suite.

Always-on contract checks (no Mesa required):
  * MRT1-only + air.discard_fragment inliner fix and removed fail-closed gate.
  * deterministic visible-function table/reference classification (frontend + scanner + loader guard).
  * atomic disk ISA cache glue wiring: identity/key, counters, kill-switch, Makefile/CI/build.sh registration.
  * ASan/UBSan C unit suites (test_air_nir_isa_cache, test_air_nir_loader), dry-run skip, privacy audit.
  * kKextBuild stays 36 and no personal paths/raw Apple IR markers leak into the new sources/docs.

Mesa integration (runs only when MESA_DIR and MESA_BUILD are set):
  * dylib ABI: exactly 6 exported symbols and exactly 3 /usr/lib dependencies.
  * MRT1+discard fixture compiles to valid GFX11 PS ISA; visible-fn fixture fails closed & classifies.
  * loader disk cache cold miss -> warm hit byte-for-byte ISA parity (compute + graphics), FC-distinct keys,
    corrupted/stale-entry rejection -> recompile -> warm hit, kill-switch bypass, concurrent processes, size bound.
  * Release/Debug dylib parity when a Debug Mesa build is present.

Strictly offline: no --live, no Metal/Vulkan/IOKit, no device, no install into /System or /Library.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src" / "nmplugin"
TOOLS = ROOT / "tools" / "stage3_air_nir_poc"
FIXTURES = ROOT / "tests" / "fixtures" / "stage3_air"
DOC = ROOT / "docs" / "STAGE3-AIR-NIR-PHASE16-GRAPHICS-CACHE.md"
MAKEFILE = ROOT / "Makefile"
PLUGIN_BUILD = SRC / "build.sh"
OFFLINE_CI = ROOT / "tools" / "nullarc_offline_ci.py"

FRONTEND_C = TOOLS / "air_nir_frontend.c"
COMPILER_C = TOOLS / "air_nir_compiler.c"
SCAN_C = TOOLS / "air_nir_scan.c"
LOADER_C = SRC / "nvmtl_air_nir_loader.c"
LOADER_H = SRC / "nvmtl_air_nir_loader.h"
ABI_H = SRC / "nvmtl_air_nir_abi.h"
CACHE_H = SRC / "nvmtl_air_nir_isa_cache.h"
CACHE_C = SRC / "nvmtl_air_nir_isa_cache.c"
NATIVE_CACHE_H = SRC / "nvmtl_native_isa_cache.h"
NATIVE_CACHE_C = SRC / "nvmtl_native_isa_cache.c"
LOADER_TEST_C = ROOT / "tests" / "test_air_nir_loader.c"
CACHE_TEST_C = ROOT / "tests" / "test_air_nir_isa_cache.c"

DYLIB_BUILD = TOOLS / "build_dylib.sh"
TOOLS_BUILD = TOOLS / "build.sh"
PHASE1_BIN = TOOLS / "air_nir_phase1"
SCAN_BIN = TOOLS / "air_nir_scan"
LOADER_BIN = ROOT / "build" / "tests" / "test_air_nir_loader"
CACHE_BIN = ROOT / "build" / "tests" / "test_air_nir_isa_cache"
OUT_DIR = ROOT / "build" / "stage3_phase16"
DYLIB = OUT_DIR / "libnullarc_air_nir.dylib"

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")
MESA_DBG = Path(os.environ.get("MESA_DIR", "")) / "build-dbg" if MESA_DIR else None

EXPECTED_SYMBOLS = {
    "_nullarc_air_nir_abi_version",
    "_nullarc_air_nir_compile",
    "_nullarc_air_nir_result_free",
    "_nullarc_air_nir_graphics_abi_version",
    "_nullarc_air_nir_compile_graphics",
    "_nullarc_air_nir_free_graphics_result",
}
EXPECTED_DEPS = {"/usr/lib/libc++.1.dylib", "/usr/lib/libSystem.B.dylib", "/usr/lib/libz.1.dylib"}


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


def nice_argv(argv):
    n = shutil.which("nice")
    return (["nice", "-n", "15"] + list(argv)) if n else list(argv)


def run(argv, env=None, cwd=ROOT, timeout=900):
    return subprocess.run(nice_argv(argv), capture_output=True, text=True, cwd=str(cwd),
                          env=env, timeout=timeout)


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


def compute_env(extra=None):
    e = {
        "NVMTL_COMPUTE_BACKEND": "native",
        "NVMTL_AIR_COMPILER": "nir",
        "NVMTL_AIR_NIR_DYLIB": str(DYLIB),
    }
    if extra:
        e.update(extra)
    return clean_env(e)


def gfx_env(extra=None):
    e = {
        "NVMTL_COMPUTE_BACKEND": "native",
        "NVMTL_AIR_COMPILER": "nir",
        "NVMTL_AIR_GRAPHICS_COMPILER": "nir",
        "NVMTL_AIR_NIR_DYLIB": str(DYLIB),
    }
    if extra:
        e.update(extra)
    return clean_env(e)


def ensure_loader_bin():
    # Makefile rules are relative ("build/tests/..."); pass the repo-relative
    # target so a clean checkout without prebuilt binaries resolves the rule.
    r = run(["make", "-j1", str(LOADER_BIN.relative_to(ROOT))])
    if r.returncode != 0:
        raise AssertionError(f"build test_air_nir_loader failed: {r.stdout}\n{r.stderr}")
    return LOADER_BIN


def ensure_cache_bin():
    r = run(["make", "-j1", str(CACHE_BIN.relative_to(ROOT))])
    if r.returncode != 0:
        raise AssertionError(f"build test_air_nir_isa_cache failed: {r.stdout}\n{r.stderr}")
    return CACHE_BIN


class Phase16ContractTests(unittest.TestCase):
    def test_files_present(self):
        for p in (FRONTEND_C, COMPILER_C, SCAN_C, LOADER_C, LOADER_H, ABI_H, CACHE_H, CACHE_C,
                  NATIVE_CACHE_H, NATIVE_CACHE_C, LOADER_TEST_C, CACHE_TEST_C, MAKEFILE,
                  PLUGIN_BUILD, OFFLINE_CI):
            self.assertTrue(p.is_file(), f"missing {p}")
        self.assertTrue(DOC.is_file(), f"missing Phase 16 doc {DOC}")
        for name in ("phase16_gfx_ps_mrt1_discard.ll", "phase16_visible_fn_ref.ll"):
            p = FIXTURES / name
            self.assertTrue(p.is_file(), name)
            txt = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", txt, name)
            self.assertIn('target triple = "air64-apple-macosx15.0.0"', txt, name)

    def test_frontend_mrt1_discard_fix(self):
        fe = read(FRONTEND_C)
        self.assertIn("Phase 16: an `unreachable` inside an inlined helper", fe)
        self.assertIn("Phase 16: MRT1-only + air.discard_fragment fragment shaders are admitted", fe)
        # The former fail-closed gate must be gone.
        self.assertNotIn("MRT1 + discard fragment shaders are not supported", fe)
        # Visible-function classification is explicit and fail-closed.
        self.assertIn("visible-function table dispatch is not supported", fe)
        self.assertIn("visible-function reference (MTL_VISIBLE_FN_REF)", fe)
        self.assertIn("air.get_function_pointer_visible_function_table", fe)
        self.assertIn("MTL_VISIBLE_FN_REF", fe)

    def test_scanner_classification(self):
        sc = read(SCAN_C)
        self.assertIn("UNSUPPORTED:VISFN:table", sc)
        self.assertIn("UNSUPPORTED:VISFN:ref", sc)
        self.assertIn('"visible-function table dispatch"', sc)
        self.assertIn('"visible-function reference"', sc)
        self.assertIn("metadata_visfn", sc)
        self.assertIn("n > 80", sc)

    def test_loader_guard_and_wiring(self):
        lc = read(LOADER_C)
        lh = read(LOADER_H)
        self.assertIn("visible_function_table", lc)
        self.assertIn("MTL_VISIBLE_FN_REF", lc)
        self.assertIn("nvmtl_air_nir_isa_cache.h", lc)
        self.assertIn("NVMTL_AIR_NIR_ISA_CACHE_EXTERNAL", lc)
        self.assertIn("loader_cache_ensure_locked", lc)
        self.assertIn("nvmtl_air_nir_isa_cache_get_compute", lc)
        self.assertIn("nvmtl_air_nir_isa_cache_put_compute", lc)
        self.assertIn("nvmtl_air_nir_isa_cache_get_graphics", lc)
        self.assertIn("nvmtl_air_nir_isa_cache_put_graphics", lc)
        for field in ("cache_hits", "cache_misses", "cache_stores", "cache_corrupt_rejects"):
            self.assertIn(field, lh)
        self.assertIn('"NVMTL_AIR_NIR_CACHE"', lh)
        self.assertIn('"NVMTL_AIR_NIR_CACHE_DIR"', lh)

    def test_cache_module_contract(self):
        ch = read(CACHE_H)
        cc = read(CACHE_C)
        for needle in ("NVMTL_AIR_NIR_CACHE_REFL_MAGIC", "NVMTL_AIR_NIR_CACHE_REFL_VERSION",
                       "NVMTL_AIR_NIR_CACHE_KIND_COMPUTE", "NVMTL_AIR_NIR_CACHE_KIND_GRAPHICS",
                       "nvmtl_air_nir_cache_build_meta", "nvmtl_air_nir_cache_compute_key",
                       "nvmtl_air_nir_cache_dylib_fingerprint", "nvmtl_air_nir_isa_cache_get_compute",
                       "nvmtl_air_nir_isa_cache_put_graphics"):
            self.assertIn(needle, ch)
        for needle in ("NAIR-SPEC-V1", "NAIR-CB-V1", "NAIR-DFP-V1", "NVMTL_AIR_NIR_CACHE_ENV",
                       "nvmtl_isa_sha256_bytes", "nvmtl_isa_cache_store", "nvmtl_isa_cache_load"):
            self.assertIn(needle, cc)
        # Native cache owns atomic temp+rename and the pinned key preimage.
        nc = read(NATIVE_CACHE_C)
        self.assertIn("NMIS-KEY-V1", nc)
        self.assertIn("rename(", nc)
        self.assertIn(".tmp.", nc)
        nh = read(NATIVE_CACHE_H)
        self.assertIn("nvmtl_isa_sha256_bytes", nh)

    def test_build_and_ci_wiring(self):
        mk = read(MAKEFILE)
        for needle in ("check-stage3-air-nir-phase16:", "test-stage3-phase16:",
                       "stage3-air-nir-phase16-dry-run:", "test-air-nir-isa-cache:",
                       "$(TEST_BIN_DIR)/test_air_nir_isa_cache"):
            self.assertIn(needle, mk)
        start = mk.index("stage3-air-nir-phase16-dry-run:")
        block = mk[start:start + 900]
        self.assertIn("skipping", block)
        self.assertNotIn("--live", block)
        pb = read(PLUGIN_BUILD)
        self.assertIn("nvmtl_air_nir_isa_cache", pb)
        self.assertIn("nvmtl_air_nir_isa_cache.o", pb)
        ci = read(OFFLINE_CI)
        self.assertIn("stage3-air-nir-phase16", ci)
        self.assertIn("stage3-air-nir-isa-cache", ci)

    def test_doc_needles(self):
        doc = read(DOC)
        for needle in (
            "Phase 16", "MRT1", "air.discard_fragment", "visible-function", "disk ISA cache",
            "NVMTL_AIR_NIR_CACHE=0", "NVMTL_AIR_NIR_CACHE_DIR", "cold", "warm", "byte-for-byte",
            "6 exported symbols", "libc++.1.dylib", "libSystem.B.dylib", "libz.1.dylib",
            "MAX_LABELS 8192", "strictly offline", "fail-closed", "kKextBuild", "36",
            "tessellation", "ray tracing", "mesh shaders", "atomic", "SHA-256",
            "0 crashes", "Release", "Debug",
        ):
            self.assertIn(needle, doc, needle)
        # A copy-pasteable future live benchmark command (documented, not executed here).
        self.assertIn("air_nir_phase1", doc)
        self.assertIn("cache_hits", doc)

    def test_kkext_build_unchanged(self):
        p = ROOT / "src" / "phxbringup" / "v2" / "PhxV2Tables.h"
        self.assertIn("kKextBuild", read(p))
        self.assertRegex(read(p), r"kKextBuild\s*=\s*36")
        self.assertNotRegex(read(p), r"kKextBuild\s*=\s*37")

    def test_raw_privacy_audit(self):
        forbidden = [
            re.compile("/" + "Users/"),
            re.compile("Library/Caches/" + "nvmtl"),
            re.compile("air" + "cache"),
            re.compile("_ZN5" + "metal"),
            re.compile("@" + "_Z"),
            re.compile("postfix" + "Primary|prefix" + "Primary"),
        ]
        targets = [CACHE_H, CACHE_C, LOADER_C, LOADER_H, LOADER_TEST_C, CACHE_TEST_C, FRONTEND_C,
                   SCAN_C, Path(__file__), DOC,
                   FIXTURES / "phase16_gfx_ps_mrt1_discard.ll",
                   FIXTURES / "phase16_visible_fn_ref.ll"]
        for p in targets:
            txt = read(p)
            for pat in forbidden:
                self.assertIsNone(pat.search(txt), f"privacy violation {pat.pattern!r} in {p}")
        audit = ROOT / ".github" / "scripts" / "privacy_audit.py"
        self.assertTrue(audit.is_file())

    def test_asan_c_unit_suites(self):
        lb = ensure_loader_bin()
        r = run([str(lb)], env=clean_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("PASS", r.stdout)
        cb = ensure_cache_bin()
        r = run([str(cb)], env=clean_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("PASS", r.stdout)
        self.assertIn("136 checks", r.stdout)

    def test_dry_run_skip_without_mesa(self):
        r = run(["make", "stage3-air-nir-phase16-dry-run", "MESA_DIR=", "MESA_BUILD="])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("skipping", r.stdout + r.stderr)


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set")
class Phase16MesaIntegrationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        OUT_DIR.mkdir(parents=True, exist_ok=True)
        env = clean_env()
        r = run(["sh", str(DYLIB_BUILD), str(DYLIB)], env=env)
        if r.returncode != 0:
            raise AssertionError(f"build_dylib.sh failed: {r.stdout}\n{r.stderr}")
        r = run(["sh", str(TOOLS_BUILD)], env=env)
        if r.returncode != 0:
            raise AssertionError(f"tools build.sh failed: {r.stdout}\n{r.stderr}")
        ensure_loader_bin()
        ensure_cache_bin()
        cls._tmpdirs = []

    @classmethod
    def tearDownClass(cls):
        for d in cls._tmpdirs:
            shutil.rmtree(d, ignore_errors=True)

    def _cache_dir(self):
        d = tempfile.mkdtemp(prefix="phase16_cache_")
        self.__class__._tmpdirs.append(d)
        return Path(d)

    def _run_loader(self, args, env):
        r = run([str(LOADER_BIN)] + list(args), env=env)
        return r

    def test_dylib_abi_exact(self):
        nm = subprocess.run(["nm", "-gU", str(DYLIB)], capture_output=True, text=True)
        exports = set()
        for line in nm.stdout.splitlines():
            parts = line.split()
            if parts and parts[-1].startswith("_nullarc"):
                exports.add(parts[-1])
        self.assertEqual(exports, EXPECTED_SYMBOLS)
        otool = subprocess.run(["otool", "-L", str(DYLIB)], capture_output=True, text=True)
        deps = set()
        for line in otool.stdout.splitlines()[1:]:
            tok = line.strip().split(" ")[0]
            if tok.startswith("/usr/lib/"):
                deps.add(tok)
        self.assertEqual(deps, EXPECTED_DEPS)

    def test_mrt1_discard_fixture_compiles(self):
        fx = FIXTURES / "phase16_gfx_ps_mrt1_discard.ll"
        r = run([str(PHASE1_BIN), "--fixture=" + str(fx), "--stage=fragment", "--allow-graphics",
                 "--dump-isa"])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("G2 " + str(fx) + " PASS", r.stdout)
        self.assertIn("discard=1", r.stdout)
        self.assertIn("col_fmt=00000040", r.stdout)
        m = re.search(r"---- ISA \((\d+) dwords\) ----\s*\n((?:0x[0-9A-Fa-f]+,?\s*)+)", r.stdout)
        self.assertIsNotNone(m, r.stdout)
        words = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{8})", m.group(2))]
        self.assertGreater(len(words), 0)
        self.assertEqual(words[-1], 0xBFB00000)

    def test_visible_fn_fails_closed_and_classifies(self):
        fx = FIXTURES / "phase16_visible_fn_ref.ll"
        r = run([str(PHASE1_BIN), "--fixture=" + str(fx), "--tg=16,16,1"])
        self.assertIn("visible-function", r.stdout + r.stderr)
        self.assertIn("FAIL", r.stdout + r.stderr)
        with tempfile.TemporaryDirectory() as td:
            shutil.copy(fx, Path(td) / fx.name)
            sc = run([str(SCAN_BIN), "--dir=" + td, "--limit=5", "--quiet"])
            out = sc.stdout + sc.stderr
            self.assertIn("UNSUPPORTED:VISFN:", out)
            self.assertIn("metadata_visfn", out)

    def test_compute_cache_cold_miss_warm_hit(self):
        fx = FIXTURES / "accum_f32.ll"
        cdir = self._cache_dir()
        args = ["--compile", str(fx), "64", "1", "1", "--dump-isa"]
        cold = self._run_loader(args, compute_env({"NVMTL_AIR_NIR_CACHE_DIR": str(cdir)}))
        self.assertEqual(cold.returncode, 0, cold.stdout + cold.stderr)
        st, tel, isa = parse_compute_output(cold.stdout)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(tel["cache_misses"], "1", tel)
        self.assertEqual(tel["cache_stores"], "1", tel)
        self.assertEqual(tel["cache_hits"], "0", tel)
        warm = self._run_loader(args, compute_env({"NVMTL_AIR_NIR_CACHE_DIR": str(cdir)}))
        self.assertEqual(warm.returncode, 0, warm.stdout + warm.stderr)
        st2, tel2, isa2 = parse_compute_output(warm.stdout)
        self.assertEqual(st2["rc"], "0", st2)
        self.assertEqual(tel2["cache_hits"], "1", tel2)
        self.assertEqual(tel2["cache_stores"], "0", tel2)
        self.assertEqual(tel2["dlopen_ok"], "1", tel2)
        self.assertEqual(isa, isa2, "cold vs warm compute ISA must be byte-for-byte identical")
        self.assertTrue(list(cdir.glob("*.nmisa")))

    def test_graphics_cache_cold_miss_warm_hit(self):
        fx = FIXTURES / "phase16_gfx_ps_mrt1_discard.ll"
        cdir = self._cache_dir()
        args = ["--compile-graphics", str(fx), "fragment", "--dump-isa"]
        cold = self._run_loader(args, gfx_env({"NVMTL_AIR_NIR_CACHE_DIR": str(cdir)}))
        self.assertEqual(cold.returncode, 0, cold.stdout + cold.stderr)
        st, tel, isa = parse_gfx_output(cold.stdout)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(tel["cache_misses"], "1", tel)
        self.assertEqual(tel["cache_stores"], "1", tel)
        warm = self._run_loader(args, gfx_env({"NVMTL_AIR_NIR_CACHE_DIR": str(cdir)}))
        self.assertEqual(warm.returncode, 0, warm.stdout + warm.stderr)
        st2, tel2, isa2 = parse_gfx_output(warm.stdout)
        self.assertEqual(st2["rc"], "0", st2)
        self.assertEqual(tel2["cache_hits"], "1", tel2)
        self.assertEqual(tel2["graphics_hits"], "1", tel2)
        self.assertEqual(isa, isa2, "cold vs warm graphics ISA must be byte-for-byte identical")

    def test_fc_distinct_keys(self):
        fx = FIXTURES / "phase14_funcconst_fold.ll"
        cdir = self._cache_dir()
        for spec in ("0=1", "0=3"):
            r = self._run_loader(["--compile", str(fx), "16", "16", "1", "--fc-spec=" + spec],
                                 compute_env({"NVMTL_AIR_COMPILER_FC": "1",
                                              "NVMTL_AIR_NIR_CACHE_DIR": str(cdir)}))
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            st, tel, _ = parse_compute_output(r.stdout)
            self.assertEqual(st["rc"], "0", st)
        entries = list(cdir.glob("*.nmisa"))
        self.assertGreaterEqual(len(entries), 2, f"expected >=2 FC-distinct cache entries, got {entries}")

    def test_corrupt_entry_rejected_then_recompiled(self):
        fx = FIXTURES / "accum_f32.ll"
        cdir = self._cache_dir()
        args = ["--compile", str(fx), "64", "1", "1"]
        cold = self._run_loader(args, compute_env({"NVMTL_AIR_NIR_CACHE_DIR": str(cdir)}))
        self.assertEqual(cold.returncode, 0, cold.stdout + cold.stderr)
        entries = list(cdir.glob("*.nmisa"))
        self.assertTrue(entries)
        target = entries[0]
        raw = bytearray(target.read_bytes())
        self.assertGreater(len(raw), 340)
        raw[320 + 8] ^= 0xFF          # corrupt the ISA payload; native CRC rejects and unlinks it
        target.write_bytes(bytes(raw))
        r = self._run_loader(args, compute_env({"NVMTL_AIR_NIR_CACHE_DIR": str(cdir)}))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, _ = parse_compute_output(r.stdout)
        self.assertEqual(st["rc"], "0", st)
        self.assertGreaterEqual(int(tel["cache_corrupt_rejects"]), 1, tel)
        self.assertEqual(tel["cache_stores"], "1", tel)
        warm = self._run_loader(args, compute_env({"NVMTL_AIR_NIR_CACHE_DIR": str(cdir)}))
        _, tel2, _ = parse_compute_output(warm.stdout)
        self.assertEqual(tel2["cache_hits"], "1", tel2)

    def test_kill_switch_bypasses_cache(self):
        fx = FIXTURES / "accum_f32.ll"
        cdir = self._cache_dir()
        args = ["--compile", str(fx), "64", "1", "1"]
        for _ in range(2):
            r = self._run_loader(args, compute_env({"NVMTL_AIR_NIR_CACHE": "0",
                                                    "NVMTL_AIR_NIR_CACHE_DIR": str(cdir)}))
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            _, tel, _ = parse_compute_output(r.stdout)
            self.assertEqual(tel["cache_hits"], "0", tel)
            self.assertEqual(tel["cache_misses"], "0", tel)
            self.assertEqual(tel["cache_stores"], "0", tel)
        self.assertEqual(list(cdir.glob("*.nmisa")), [], "kill-switch must not write cache entries")

    def test_concurrent_processes_are_safe(self):
        fx = FIXTURES / "accum_f32.ll"
        cdir = self._cache_dir()
        argv = [str(LOADER_BIN), "--compile", str(fx), "64", "1", "1"]
        env = compute_env({"NVMTL_AIR_NIR_CACHE_DIR": str(cdir)})
        procs = [subprocess.Popen(nice_argv(argv), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                  text=True, cwd=str(ROOT), env=env) for _ in range(4)]
        outs = [p.communicate(timeout=600)[0] for p in procs]
        for i, p in enumerate(procs):
            self.assertEqual(p.returncode, 0, outs[i])
            _, tel, _ = parse_compute_output(outs[i])
            self.assertEqual(tel["hits"], "1", tel)
        warm = self._run_loader(["--compile", str(fx), "64", "1", "1"], env)
        _, tel2, _ = parse_compute_output(warm.stdout)
        self.assertEqual(tel2["cache_hits"], "1", tel2)

    def test_release_debug_dylib_parity(self):
        if not MESA_DBG or not (MESA_DBG / "src" / "compiler" / "nir" / "libnir.a").is_file():
            self.skipTest("no Debug Mesa build present")
        dbg_dylib = OUT_DIR / "libnullarc_air_nir_dbg.dylib"
        env = clean_env({"MESA_BUILD": str(MESA_DBG)})
        r = run(["sh", str(DYLIB_BUILD), str(dbg_dylib)], env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        nm = subprocess.run(["nm", "-gU", str(dbg_dylib)], capture_output=True, text=True)
        exports = {p.split()[-1] for p in nm.stdout.splitlines() if p.split() and p.split()[-1].startswith("_nullarc")}
        self.assertEqual(exports, EXPECTED_SYMBOLS)
        fx = FIXTURES / "phase16_gfx_ps_mrt1_discard.ll"
        r = run([str(PHASE1_BIN), "--fixture=" + str(fx), "--stage=fragment", "--allow-graphics"])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("PASS", r.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
