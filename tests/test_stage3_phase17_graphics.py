#!/usr/bin/env python3
# NullMoth NVIDIA driver for macOS
# Copyright (c) 2026 NullMoth Systems.
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Stage 3 Phase 17 (Wave 8A / W8-C1) offline acceptance suite.

Always-on contract checks (no Mesa required):
  * Post-tessellation vertex shader lowering: !"air.patch" metadata is accepted on !air.vertex with the patch
    index (air.patch_id, 1 USER_DATA word) and in-patch coordinate (air.position_in_patch, float2 = 2 words)
    modelled as explicit arguments rather than collapsed to one word; the runtime loader keeps air.patch
    strictly fail-closed before dlopen.
  * Argument layout accounting for the new kinds in both direct USER_DATA and overflow argument-table modes.
  * W8-C1b native Set-0 inline push-constant mask: radv_shader_info.inline_push_constant_mask decoded at
    binary offset 0x48 and reconciled against the static SPIR-V scan so p3_quant_matmul_gemv (tg 32x2x1,
    dead gid.x member 3) is no longer refused; dispatch packs scalars from the compiled mask.
  * ASan/UBSan C unit suites: test_native_compute_backend (includes the gemv regression) and
    test_air_nir_loader (air.patch runtime refusal).
  * Makefile / offline-CI wiring, kKextBuild stays 36, privacy audit.

Mesa integration (runs only when MESA_DIR and MESA_BUILD are set):
  * dylib ABI: exactly 6 exported symbols and exactly 3 /usr/lib dependencies.
  * Both MIT Phase 17 fixtures compile through air_nir_phase1 and directly through the dylib
    (nullarc_air_nir_compile_graphics), producing valid GFX11 Wave32 VS ISA ending in s_endpgm and the exact
    direct / argument-table patch argument layouts.
  * Scanner classification on a synthetic two-module directory: 2/2 pass, 0 crashes.
  * Loader refuses air.patch fail-closed pre-dlopen even with the dylib present.
  * Release/Debug dylib parity for fixture compile + layout.

Strictly offline: no --live, no Metal/Vulkan/IOKit, no device, no install into /System or /Library.
"""
import ctypes as c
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
DOC = ROOT / "docs" / "STAGE3-AIR-NIR-PHASE17-GRAPHICS-PARITY.md"
MAKEFILE = ROOT / "Makefile"
OFFLINE_CI = ROOT / "tools" / "nullarc_offline_ci.py"

FRONTEND_C = TOOLS / "air_nir_frontend.c"
INTERNAL_H = TOOLS / "air_nir_internal.h"
DYLIB_C = TOOLS / "air_nir_dylib.c"
LOADER_C = SRC / "nvmtl_air_nir_loader.c"
ABI_H = SRC / "nvmtl_air_nir_abi.h"
RADV_BIN_H = SRC / "nvmtl_radv_binary.h"
RADV_BIN_C = SRC / "nvmtl_radv_binary.c"
NATIVE_ABI_H = SRC / "nvmtl_native_abi.h"
VK_C = SRC / "nvmtl_vk.c"
VK_H = SRC / "nvmtl_vk.h"
BACKEND_TEST_C = ROOT / "tests" / "test_native_compute_backend.c"
LOADER_TEST_C = ROOT / "tests" / "test_air_nir_loader.c"

DYLIB_BUILD = TOOLS / "build_dylib.sh"
TOOLS_BUILD = TOOLS / "build.sh"
PHASE1_BIN = TOOLS / "air_nir_phase1"
SCAN_BIN = TOOLS / "air_nir_scan"
LOADER_BIN = ROOT / "build" / "tests" / "test_air_nir_loader"
BACKEND_BIN = ROOT / "build" / "tests" / "test_native_compute_backend"
OUT_DIR = ROOT / "build" / "stage3_phase17"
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

DIRECT_FIXTURE = "phase17_gfx_vs_patch_direct.ll"
ARGTABLE_FIXTURE = "phase17_gfx_vs_patch_argtable.ll"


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
            isa = [int(x, 16) for x in line[len("GFX_ISA "):].split()]
    return status, tel, isa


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


def ensure_backend_bin():
    r = run(["make", "-j1", str(BACKEND_BIN)])
    if r.returncode != 0:
        raise AssertionError(f"build test_native_compute_backend failed: {r.stdout}\n{r.stderr}")
    return BACKEND_BIN


def ensure_loader_bin():
    r = run(["make", "-j1", str(LOADER_BIN)])
    if r.returncode != 0:
        raise AssertionError(f"build test_air_nir_loader failed: {r.stdout}\n{r.stderr}")
    return LOADER_BIN


# ---- Graphics ABI v2 result layout (for direct dylib calls via ctypes) ----------------------------------------
class _GFXOpts(c.Structure):
    _fields_ = [
        ("struct_size", c.c_uint32), ("stage", c.c_uint32),
        ("wave_size", c.c_uint32), ("flags", c.c_uint32),
    ]


class _ArgSlot(c.Structure):
    _fields_ = [
        ("kind", c.c_uint32), ("index", c.c_uint32),
        ("offset", c.c_uint32), ("size", c.c_uint32),
    ]


class _GFXResult(c.Structure):
    _fields_ = [
        ("struct_size", c.c_uint32), ("abi_version", c.c_uint32),
        ("stage", c.c_uint32), ("reason", c.c_uint32),
        ("isa", c.POINTER(c.c_uint8)), ("isa_bytes", c.c_size_t),
        ("instructions", c.c_uint32), ("vgprs", c.c_uint32), ("sgprs", c.c_uint32),
        ("lds_bytes", c.c_uint32), ("wave_size", c.c_uint32), ("exec_size", c.c_uint32),
        ("scratch_bytes_per_wave", c.c_uint32),
        ("rsrc1", c.c_uint32), ("rsrc2", c.c_uint32), ("rsrc3", c.c_uint32), ("rsrc4", c.c_uint32),
        ("num_inputs", c.c_uint32), ("num_outputs", c.c_uint32),
        ("has_discard", c.c_uint32), ("has_textures", c.c_uint32),
        ("n_textures", c.c_uint32), ("n_samplers", c.c_uint32),
        ("spi_vs_out_config", c.c_uint32), ("spi_shader_pos_format", c.c_uint32),
        ("pa_cl_vs_out_cntl", c.c_uint32), ("vs_param_exports", c.c_uint32),
        ("vs_has_attr_ring", c.c_uint32),
        ("spi_ps_input_ena", c.c_uint32), ("spi_ps_input_addr", c.c_uint32),
        ("spi_ps_in_control", c.c_uint32), ("spi_shader_col_format", c.c_uint32),
        ("cb_shader_mask", c.c_uint32), ("spi_baryc_cntl", c.c_uint32),
        ("db_shader_control", c.c_uint32), ("spi_ps_input_cntl_count", c.c_uint32),
        ("spi_ps_input_cntl", c.c_uint32 * 32),
        ("user_sgprs", c.c_uint32), ("desc_table_sgpr_offset", c.c_uint32),
        ("attr_ring_sgpr_offset", c.c_uint32), ("arg_abi", c.c_uint32),
        ("arg_buffer_bytes", c.c_uint32),
        ("n_buffers", c.c_uint32), ("n_scalars", c.c_uint32), ("n_arg_slots", c.c_uint32),
        ("arg_slots", _ArgSlot * 64),
        ("diagnostic", c.c_char * 256),
    ]


def compile_graphics_direct(dylib_path: Path, fixture: Path):
    lib = c.CDLL(str(dylib_path))
    lib.nullarc_air_nir_compile_graphics.argtypes = [
        c.c_char_p, c.POINTER(_GFXOpts), c.POINTER(_GFXResult)
    ]
    lib.nullarc_air_nir_compile_graphics.restype = c.c_int
    lib.nullarc_air_nir_free_graphics_result.argtypes = [c.POINTER(_GFXResult)]
    opts = _GFXOpts(c.sizeof(_GFXOpts), 2, 32, 0)  # VERTEX, Wave32
    res = _GFXResult()
    rc = lib.nullarc_air_nir_compile_graphics(fixture.read_bytes(), c.byref(opts), c.byref(res))
    info = {
        "rc": rc,
        "reason": res.reason,
        "diag": res.diagnostic.decode(errors="replace").rstrip("\x00"),
        "struct_size": res.struct_size,
        "expected_struct_size": c.sizeof(_GFXResult),
        "abi_version": res.abi_version,
        "stage": res.stage,
        "wave_size": res.wave_size,
        "isa_bytes": res.isa_bytes,
        "last_word": None,
        "user_sgprs": res.user_sgprs,
        "attr_ring_sgpr_offset": res.attr_ring_sgpr_offset,
        "arg_abi": res.arg_abi,
        "arg_buffer_bytes": res.arg_buffer_bytes,
        "n_buffers": res.n_buffers,
        "n_scalars": res.n_scalars,
        "n_arg_slots": res.n_arg_slots,
        "slots": [(res.arg_slots[i].kind, res.arg_slots[i].index,
                   res.arg_slots[i].offset, res.arg_slots[i].size)
                  for i in range(res.n_arg_slots)],
        "vs_has_attr_ring": res.vs_has_attr_ring,
        "num_outputs": res.num_outputs,
    }
    if res.isa and res.isa_bytes >= 4:
        raw = c.string_at(res.isa, res.isa_bytes)
        info["last_word"] = int.from_bytes(raw[-4:], "little")
    lib.nullarc_air_nir_free_graphics_result(c.byref(res))
    return info


class Phase17ContractTests(unittest.TestCase):
    def test_files_present(self):
        for p in (FRONTEND_C, INTERNAL_H, DYLIB_C, LOADER_C, ABI_H, RADV_BIN_H, RADV_BIN_C,
                  NATIVE_ABI_H, VK_C, VK_H, BACKEND_TEST_C, LOADER_TEST_C, MAKEFILE, OFFLINE_CI):
            self.assertTrue(p.is_file(), f"missing {p}")
        self.assertTrue(DOC.is_file(), f"missing Phase 17 doc {DOC}")
        for name in (DIRECT_FIXTURE, ARGTABLE_FIXTURE):
            p = FIXTURES / name
            self.assertTrue(p.is_file(), name)
            txt = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", txt, name)
            self.assertIn('target triple = "air64-apple-macosx15.0.0"', txt, name)
            self.assertIn('!"air.patch"', txt, name)
            self.assertIn('!"air.patch_id"', txt, name)
            self.assertIn('!"air.position_in_patch"', txt, name)

    def test_frontend_patch_lowering_contract(self):
        fe = read(FRONTEND_C)
        ih = read(INTERNAL_H)
        for needle in ("AIR_ARG_PATCH_ID", "AIR_ARG_POSITION_IN_PATCH",
                       "air.patch_id", "air.position_in_patch",
                       "air_nir_arg_type_components(m) != 2u", "arg_type_bits(m) != 32u"):
            self.assertIn(needle, fe, needle)
        self.assertIn("AIR_ARG_PATCH_ID", ih)
        self.assertIn("AIR_ARG_POSITION_IN_PATCH", ih)
        self.assertIn("patch_id_arg", ih)
        self.assertIn("patch_pos_arg", ih)
        self.assertIn("num_scalar_words", ih)
        # The old blanket Phase 9 air.patch refusal is gone.
        self.assertNotIn("tessellation patch vertex shaders (air.patch) are not supported", fe)
        # Runtime loader still refuses air.patch fail-closed before dlopen.
        lc = read(LOADER_C)
        self.assertIn('strstr(ll, "air.patch") != NULL', lc)
        self.assertIn("unsupported runtime feature (fail closed)", lc)

    def test_dylib_layout_accounts_for_patch_word_widths(self):
        dc = read(DYLIB_C)
        self.assertIn("AIR_ARG_PATCH_ID", dc)
        self.assertIn("AIR_ARG_POSITION_IN_PATCH", dc)
        self.assertIn("k == AIR_ARG_POSITION_IN_PATCH", dc)
        # Both fill_layout and fill_graphics_layout must account for the 2-word position_in_patch slot.
        self.assertGreaterEqual(dc.count("const unsigned words = (k == AIR_ARG_POSITION_IN_PATCH) ? 2u : 1u;"), 2)

    def test_w8c1b_native_inline_pc_mask_contract(self):
        rh = read(RADV_BIN_H)
        rc = read(RADV_BIN_C)
        nh = read(NATIVE_ABI_H)
        vkc = read(VK_C) + read(SRC / "nvmtl_native_vk_runtime.c")
        vkh = read(VK_H)
        for needle in ("NVMTL_RADV_INLINE_PC_MASK_OFFSET", "0x48u",
                       "have_inline_pc_mask", "inline_push_constant_mask"):
            self.assertIn(needle, rh, needle)
        for needle in ("NVMTL_RADV_INLINE_PC_MASK_OFFSET", "have_inline_pc_mask",
                       "inline_push_constant_mask"):
            self.assertIn(needle, rc, needle)
        self.assertIn("nvmtl_native_abi_reconcile_pc_mask", nh)
        self.assertIn("(packed_mask & ~static_mask) != 0u", nh)
        self.assertIn("nvmtl_native_abi_reconcile_pc_mask", vkc)
        self.assertIn("ex.abi.have_inline_pc_mask", vkc)
        self.assertIn("ex.abi.inline_push_constant_mask", vkc)
        self.assertIn("v->pc_mask = eff_pc_mask", vkc)
        self.assertIn("v->pc_count = eff_pc_count", vkc)
        self.assertIn("((v->pc_mask >> m) & 1u)", vkc)
        self.assertIn("if (nsc != v->pc_count) built = 0;", vkc)
        self.assertIn("pc_mask, pc_count;", vkh)
        self.assertIn("test_w8c1b_set0_inline_pc_mask_gemv", read(BACKEND_TEST_C))

    def test_build_and_ci_wiring(self):
        mk = read(MAKEFILE)
        for needle in ("check-stage3-air-nir-phase17:", "test-stage3-phase17:",
                       "stage3-air-nir-phase17-dry-run:"):
            self.assertIn(needle, mk)
        start = mk.index("stage3-air-nir-phase17-dry-run:")
        block = mk[start:start + 700]
        self.assertIn("skipping", block)
        self.assertNotIn("--live", block)
        ci = read(OFFLINE_CI)
        self.assertIn("stage3-air-nir-phase17", ci)

    def test_doc_needles(self):
        doc = read(DOC)
        for needle in (
            "Phase 17", "air.patch", "air.patch_id", "air.position_in_patch",
            "p3_quant_matmul_gemv", "inline_push_constant_mask", "0x48",
            "reconcile", "109/113", "111/113", "6 exported symbols",
            "libc++.1.dylib", "libSystem.B.dylib", "libz.1.dylib",
            "MAX_LABELS 8192", "strictly offline", "fail-closed", "kKextBuild", "36",
            "0 crashes", "Release", "Debug",
        ):
            self.assertIn(needle, doc, needle)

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
        targets = [FRONTEND_C, INTERNAL_H, DYLIB_C, RADV_BIN_H, RADV_BIN_C,
                   NATIVE_ABI_H, VK_C, VK_H, BACKEND_TEST_C, Path(__file__), DOC,
                   FIXTURES / DIRECT_FIXTURE, FIXTURES / ARGTABLE_FIXTURE]
        for p in targets:
            txt = read(p)
            for pat in forbidden:
                self.assertIsNone(pat.search(txt), f"privacy violation {pat.pattern!r} in {p}")
        audit = ROOT / ".github" / "scripts" / "privacy_audit.py"
        self.assertTrue(audit.is_file())

    def test_asan_c_unit_suites(self):
        bb = ensure_backend_bin()
        r = run([str(bb)], env=clean_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        m = re.search(r"test_native_compute_backend: OK \((\d+) checks\)", r.stdout)
        self.assertIsNotNone(m, r.stdout + r.stderr)
        self.assertGreaterEqual(int(m.group(1)), 4784, "W8-C1b gemv regression checks must run")
        lb = ensure_loader_bin()
        r = run([str(lb)], env=clean_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("PASS", r.stdout)

    def test_dry_run_skip_without_mesa(self):
        r = run(["make", "stage3-air-nir-phase17-dry-run", "MESA_DIR=", "MESA_BUILD="])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("skipping", r.stdout + r.stderr)


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set")
class Phase17MesaIntegrationTests(unittest.TestCase):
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
        ensure_backend_bin()
        ensure_loader_bin()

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

    def test_fixtures_compile_via_phase1(self):
        expectations = {
            DIRECT_FIXTURE: ("user_sgpr=11", "attr_ring=1"),
            ARGTABLE_FIXTURE: ("user_sgpr=6", "attr_ring=1"),
        }
        for name, needles in expectations.items():
            fx = FIXTURES / name
            r = run([str(PHASE1_BIN), "--fixture=" + str(fx), "--stage=vertex",
                     "--allow-graphics", "--dump-isa"])
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("G2 " + str(fx) + " PASS", r.stdout)
            for n in needles:
                self.assertIn(n, r.stdout)
            m = re.search(r"---- ISA \((\d+) dwords\) ----\s*\n((?:0x[0-9A-Fa-f]+,?\s*)+)", r.stdout)
            self.assertIsNotNone(m, r.stdout)
            words = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{8})", m.group(2))]
            self.assertGreater(len(words), 0)
            self.assertEqual(words[-1], 0xBFB00000)

    def test_dylib_direct_compile_and_patch_layout(self):
        d_info = compile_graphics_direct(DYLIB, FIXTURES / DIRECT_FIXTURE)
        self.assertEqual(d_info["rc"], 0, d_info["diag"])
        self.assertEqual(d_info["reason"], 0)
        self.assertEqual(d_info["struct_size"], d_info["expected_struct_size"])
        self.assertEqual(d_info["abi_version"], 2)
        self.assertEqual(d_info["stage"], 2)
        self.assertEqual(d_info["wave_size"], 32)
        self.assertEqual(d_info["last_word"], 0xBFB00000)
        self.assertEqual(d_info["arg_abi"], 0)          # DIRECT
        self.assertEqual(d_info["user_sgprs"], 11)      # 2 buffers (4) + patchCoord (2) + patchID (1) + attr_ring (4)
        self.assertEqual(d_info["n_buffers"], 2)
        self.assertEqual(d_info["n_scalars"], 2)
        self.assertEqual(d_info["n_arg_slots"], 4)
        self.assertEqual(d_info["slots"], [
            (0, 0, 0, 2),   # buffer 0: USER_DATA words 0..1
            (0, 1, 2, 2),   # buffer 1: words 2..3
            (1, 0, 4, 2),   # air.position_in_patch: float2, words 4..5
            (1, 1, 6, 1),   # air.patch_id: 1 word, word 6
        ])
        self.assertEqual(d_info["attr_ring_sgpr_offset"], 7)
        self.assertEqual(d_info["vs_has_attr_ring"], 1)

        a_info = compile_graphics_direct(DYLIB, FIXTURES / ARGTABLE_FIXTURE)
        self.assertEqual(a_info["rc"], 0, a_info["diag"])
        self.assertEqual(a_info["reason"], 0)
        self.assertEqual(a_info["last_word"], 0xBFB00000)
        self.assertEqual(a_info["arg_abi"], 1)          # ARG_TABLE
        self.assertEqual(a_info["user_sgprs"], 6)       # arg table GPUVA (2) + attr_ring (4)
        self.assertEqual(a_info["n_buffers"], 7)
        self.assertEqual(a_info["n_scalars"], 2)
        self.assertEqual(a_info["n_arg_slots"], 9)
        self.assertEqual(a_info["arg_buffer_bytes"], 72)
        self.assertEqual(a_info["slots"][:7], [
            (0, i, i * 8, 8) for i in range(7)
        ])
        self.assertEqual(a_info["slots"][7], (1, 0, 56, 8))  # position_in_patch: 8-byte slot
        self.assertEqual(a_info["slots"][8], (1, 1, 64, 4))  # patch_id: 4-byte slot

    def test_scanner_passes_phase17_fixtures(self):
        with tempfile.TemporaryDirectory() as td:
            for name in (DIRECT_FIXTURE, ARGTABLE_FIXTURE):
                shutil.copy(FIXTURES / name, Path(td) / name)
            r = run([str(SCAN_BIN), "--dir=" + td, "--graphics", "--allow-textures",
                     "--timeout=10", "--limit=10", "--quiet"])
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            out = r.stdout + r.stderr
            self.assertIn("pass_g2_aco_zero_diag 2", out)
            self.assertIn("crashes              0", out)
            self.assertNotIn("UNSUPPORTED", out)

    def test_loader_keeps_air_patch_fail_closed(self):
        for name in (DIRECT_FIXTURE, ARGTABLE_FIXTURE):
            r = run([str(LOADER_BIN), "--compile-graphics", str(FIXTURES / name), "vertex"],
                    env=gfx_env())
            self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
            st, tel, isa = parse_gfx_output(r.stdout + r.stderr)
            self.assertIsNotNone(st, r.stdout + r.stderr)
            self.assertEqual(st.get("rc"), "-6", st)
            self.assertEqual(st.get("reason"), "3", st)
            self.assertIn("AIR graphics module uses an unsupported runtime feature (fail closed)",
                          r.stdout + r.stderr)
            self.assertEqual(tel.get("dlopen_ok"), "0", tel)
            self.assertIsNone(isa)

    def test_release_debug_dylib_parity(self):
        if not MESA_DBG or not (MESA_DBG / "src" / "compiler" / "nir" / "libnir.a").is_file():
            self.skipTest("no Debug Mesa build present")
        dbg_dylib = OUT_DIR / "libnullarc_air_nir_dbg.dylib"
        env = clean_env({"MESA_BUILD": str(MESA_DBG)})
        r = run(["sh", str(DYLIB_BUILD), str(dbg_dylib)], env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        nm = subprocess.run(["nm", "-gU", str(dbg_dylib)], capture_output=True, text=True)
        exports = {p.split()[-1] for p in nm.stdout.splitlines()
                   if p.split() and p.split()[-1].startswith("_nullarc")}
        self.assertEqual(exports, EXPECTED_SYMBOLS)
        for name in (DIRECT_FIXTURE, ARGTABLE_FIXTURE):
            rel = compile_graphics_direct(DYLIB, FIXTURES / name)
            dbg = compile_graphics_direct(dbg_dylib, FIXTURES / name)
            self.assertEqual(dbg["rc"], 0, dbg["diag"])
            self.assertEqual(dbg["reason"], 0)
            self.assertEqual(dbg["last_word"], 0xBFB00000)
            for key in ("arg_abi", "user_sgprs", "n_buffers", "n_scalars", "n_arg_slots",
                        "arg_buffer_bytes", "attr_ring_sgpr_offset", "slots"):
                self.assertEqual(dbg[key], rel[key], f"{name}: {key} differs Release vs Debug")


if __name__ == "__main__":
    unittest.main(verbosity=2)
