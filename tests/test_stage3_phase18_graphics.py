#!/usr/bin/env python3
# NullMoth NVIDIA driver for macOS
# Copyright (c) 2026 NullMoth Systems.
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Stage 3 Phase 18 (Wave 16 / W16-NM1) offline acceptance suite.

Always-on contract checks (no Mesa required):
  * Frontend Phase 18 lowering: air.point_coord (fragment float2 -> PT_SPRITE_TEX PS input slot),
    air.base_instance (VS {base_vertex, start_instance} USER_DATA pair / PS single word), sample_texture_2d
    is_lod/bias/offset argument semantics, and sample_texture_2d_array is_lod/min_lod handling.
  * Graphics ABI v2 unchanged (2u) and Compute ABI v1 unchanged (1u); kKextBuild stays 36.
  * Loader controlled guard relaxations: texture2d_array / depth2d graphics modules require the explicit
    NVMTL_AIR_COMPILER_GFX_TEX_EXT=1 (or NVMTL_AIR_COMPILER_TEX=1) token; default fail-closed. Always-closed
    feature guards (texture3d/texturecube/texture1d/texture2d_ms/texture_buffer/array_ref/argbuf/tess/visfn/
    raytracing) stay intact.
  * C unit suite test_air_nir_loader (ASan/UBSan) covers selection rules, graphics binding-map texture kinds
    (TEXTURE_2D_ARRAY / DEPTH_2D), new sysval metadata, base_instance layout slot, MRT3/4 metadata, FC
    fail-closed defaults and opt-in admission.
  * Doc + privacy audit + exact 6 exported symbols / 3 /usr/lib dependencies when the dylib is built.

Mesa integration (runs only when MESA_DIR and MESA_BUILD are set):
  * Phase 18 fixtures compile through air_nir_phase1 and directly through the dylib
    (nullarc_air_nir_compile_graphics), and through the loader's Graphics ABI v2 entry points, including
    nvmtl_air_nir_compile_graphics_g2_ex FC specialization.
  * FC contract: required constant supplied -> specialized ISA distinct per value; required constant missing
    -> fail-closed; optional constant omitted -> deterministic zero/false fold identical to explicit zero;
    MTL_FC_INIT fixture shape verified for VS and PS.
  * G2 guard gating: texture2d_array/depth2d fail closed by default, admitted only with the explicit token;
    legacy Graphics ABI v2 compile keeps the Phase 13 depth2d contract.
  * MRT3/MRT4 col_format 0x444 / 0x4444 metadata; VS texture binding layout; Release/Debug dylib parity.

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
DOC = ROOT / "docs" / "STAGE3-AIR-NIR-PHASE18.md"

FRONTEND_C = TOOLS / "air_nir_frontend.c"
INTERNAL_H = TOOLS / "air_nir_internal.h"
DYLIB_C = TOOLS / "air_nir_dylib.c"
TOOLS_ABI_H = TOOLS / "air_nir_abi.h"
LOADER_C = SRC / "nvmtl_air_nir_loader.c"
LOADER_H = SRC / "nvmtl_air_nir_loader.h"
ABI_H = SRC / "nvmtl_air_nir_abi.h"
GFX_LAYOUT_C = SRC / "nvmtl_air_nir_gfx_layout.c"
GFX_LAYOUT_H = SRC / "nvmtl_air_nir_gfx_layout.h"
LOADER_TEST_C = ROOT / "tests" / "test_air_nir_loader.c"
LOADER_BIN = ROOT / "build" / "tests" / "test_air_nir_loader"
DYLIB_BUILD = TOOLS / "build_dylib.sh"
TOOLS_BUILD = TOOLS / "build.sh"
PHASE1_BIN = TOOLS / "air_nir_phase1"
OUT_DIR = ROOT / "build" / "stage3_phase18"
DYLIB = OUT_DIR / "libnullarc_air_nir.dylib"

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")
MESA_DBG = Path(MESA_DIR) / "build-dbg" if MESA_DIR else None

EXPECTED_SYMBOLS = {
    "_nullarc_air_nir_abi_version",
    "_nullarc_air_nir_compile",
    "_nullarc_air_nir_result_free",
    "_nullarc_air_nir_graphics_abi_version",
    "_nullarc_air_nir_compile_graphics",
    "_nullarc_air_nir_free_graphics_result",
}
EXPECTED_DEPS = {"/usr/lib/libc++.1.dylib", "/usr/lib/libSystem.B.dylib", "/usr/lib/libz.1.dylib"}

PHASE18_FIXTURES = [
    "phase18_gfx_vs_fc.ll",
    "phase18_gfx_ps_fc.ll",
    "phase18_gfx_ps_fc_staticinit.ll",
    "phase18_gfx_ps_fc_staticinit_optional.ll",
    "phase18_gfx_ps_fc_i1.ll",
    "phase18_gfx_ps_i1_runtime.ll",
    "phase18_gfx_ps_point_coord.ll",
    "phase18_gfx_ps_point_coord_only.ll",
    "phase18_gfx_vs_base_instance.ll",
    "phase18_gfx_ps_base_instance.ll",
    "phase18_gfx_ps_tex2d_array.ll",
    "phase18_gfx_ps_depth2d_compare.ll",
    "phase18_gfx_ps_sample_lod.ll",
    "phase18_gfx_vs_tex2d.ll",
    "phase18_gfx_ps_mrt3.ll",
    "phase18_gfx_ps_mrt4.ll",
    "phase18_tex2d_array_ops.ll",
    "phase18_tex_depth2d_compare.ll",
]


def read(p: Path) -> str:
    return p.read_text(encoding="utf-8")


def clean_env(extra=None):
    env = {
        k: v
        for k, v in os.environ.items()
        if not k.startswith("NVMTL_")
        and not k.startswith("NULLARC_AIR_")
        and k not in ("AIR_NIR_DUMP_NIR", "AIR_NIR_DUMP_ASM", "AIR_SCAN_VERBOSE")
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


def ensure_loader_bin():
    r = run(["make", "-j1", str(LOADER_BIN.relative_to(ROOT))])
    if r.returncode != 0:
        raise AssertionError(f"build test_air_nir_loader failed: {r.stdout}\n{r.stderr}")
    return LOADER_BIN


def gfx_env(extra=None, dylib=None):
    e = {
        "NVMTL_AIR_GRAPHICS_COMPILER": "nir",
        "NVMTL_AIR_NIR_DYLIB": str(dylib or DYLIB),
        "NVMTL_AIR_NIR_CACHE": "0",
    }
    if extra:
        e.update(extra)
    return clean_env(e)


def compute_env(extra=None, dylib=None):
    e = {
        "NVMTL_COMPUTE_BACKEND": "native",
        "NVMTL_AIR_COMPILER": "nir",
        "NVMTL_AIR_NIR_DYLIB": str(dylib or DYLIB),
        "NVMTL_AIR_NIR_CACHE": "0",
    }
    if extra:
        e.update(extra)
    return clean_env(e)


# ---- Graphics ABI v2 result layout (direct dylib calls via ctypes) --------------------------------------------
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


def compile_graphics_direct(dylib_path: Path, fixture: Path, stage: int, allow_tex: bool):
    lib = c.CDLL(str(dylib_path))
    lib.nullarc_air_nir_compile_graphics.argtypes = [
        c.c_char_p, c.POINTER(_GFXOpts), c.POINTER(_GFXResult)
    ]
    lib.nullarc_air_nir_compile_graphics.restype = c.c_int
    lib.nullarc_air_nir_free_graphics_result.argtypes = [c.POINTER(_GFXResult)]
    flags = 1 if allow_tex else 0
    opts = _GFXOpts(c.sizeof(_GFXOpts), stage, 32, flags)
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
        "instructions": res.instructions,
        "vgprs": res.vgprs,
        "sgprs": res.sgprs,
        "scratch": res.scratch_bytes_per_wave,
        "rsrc1": res.rsrc1, "rsrc2": res.rsrc2, "rsrc3": res.rsrc3, "rsrc4": res.rsrc4,
        "num_inputs": res.num_inputs,
        "num_outputs": res.num_outputs,
        "has_textures": res.has_textures,
        "n_textures": res.n_textures,
        "n_samplers": res.n_samplers,
        "user_sgprs": res.user_sgprs,
        "desc_sgpr": res.desc_table_sgpr_offset,
        "attr_ring_sgpr": res.attr_ring_sgpr_offset,
        "arg_abi": res.arg_abi,
        "arg_buffer_bytes": res.arg_buffer_bytes,
        "n_buffers": res.n_buffers,
        "n_scalars": res.n_scalars,
        "n_arg_slots": res.n_arg_slots,
        "slots": [(res.arg_slots[i].kind, res.arg_slots[i].index,
                   res.arg_slots[i].offset, res.arg_slots[i].size)
                  for i in range(res.n_arg_slots)],
        "spi_ps_input_ena": res.spi_ps_input_ena,
        "spi_ps_in_control": res.spi_ps_in_control,
        "spi_shader_col_format": res.spi_shader_col_format,
        "cb_shader_mask": res.cb_shader_mask,
        "spi_ps_input_cntl_count": res.spi_ps_input_cntl_count,
        "ps_cntl": [res.spi_ps_input_cntl[i] for i in range(res.spi_ps_input_cntl_count)],
        "vs_param_exports": res.vs_param_exports,
        "vs_has_attr_ring": res.vs_has_attr_ring,
    }
    if res.isa and res.isa_bytes >= 4:
        raw = c.string_at(res.isa, res.isa_bytes)
        info["last_word"] = int.from_bytes(raw[-4:], "little")
        info["isa_sha"] = __import__("hashlib").sha256(raw).hexdigest()
    lib.nullarc_air_nir_free_graphics_result(c.byref(res))
    return info


def run_phase1(fixture: Path, stage: str, allow_tex: bool = False, fc_spec: str = None, dump_nir=False):
    argv = [str(PHASE1_BIN), "--fixture=" + str(fixture), "--stage=" + stage, "--quiet", "--dump-isa"]
    if stage in ("vertex", "fragment"):
        argv.append("--allow-graphics")
    if allow_tex:
        argv.append("--allow-textures")
    if fc_spec:
        argv.append("--fc-spec=" + fc_spec)
    env = clean_env({"AIR_NIR_DUMP_NIR": "1"} if dump_nir else None)
    return run(argv, env=env)


class Phase18ContractTests(unittest.TestCase):
    def test_files_present(self):
        for p in (FRONTEND_C, INTERNAL_H, DYLIB_C, TOOLS_ABI_H, LOADER_C, LOADER_H, ABI_H,
                  GFX_LAYOUT_C, GFX_LAYOUT_H, LOADER_TEST_C):
            self.assertTrue(p.is_file(), f"missing {p}")
        self.assertTrue(DOC.is_file(), f"missing Phase 18 doc {DOC}")
        for name in PHASE18_FIXTURES:
            p = FIXTURES / name
            self.assertTrue(p.is_file(), name)
            txt = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", txt, name)
            self.assertIn('target triple = "air64-apple-macosx15.0.0"', txt, name)

    def test_frontend_and_loader_phase18_contract(self):
        fe = read(FRONTEND_C)
        ih = read(INTERNAL_H)
        dc = read(DYLIB_C)
        lc = read(LOADER_C)
        lh = read(LOADER_H)
        ah = read(ABI_H)
        glc = read(GFX_LAYOUT_C)
        for needle in (
            "AIR_ARG_POINT_COORD", "AIR_ARG_BASE_INSTANCE",
            "air.point_coord", "air.base_instance",
            "nir_load_base_instance", "VARYING_SLOT_PNTC",
            "0x00020020u", "PT_SPRITE_TEX",
            "air_tex_lod_flag", "nir_tex_src_bias", "nir_tex_src_min_lod",
            "use_implicit_lod",
        ):
            self.assertIn(needle, fe, needle)
        for needle in ("AIR_ARG_POINT_COORD", "AIR_ARG_BASE_INSTANCE", "ps_uses_point_coord",
                       "has_base_instance"):
            self.assertIn(needle, ih, needle)
        self.assertIn("NULLARC_AIR_NIR_SLOT_BASE_INSTANCE", dc)
        self.assertIn("NULLARC_AIR_NIR_SLOT_BASE_INSTANCE 4u", ah)
        self.assertIn("NVMTL_AIR_COMPILER_GFX_TEX_EXT", lh)
        self.assertIn("#define NVMTL_AIR_NIR_TEX_KIND_DEPTH_2D         5u", lh)
        for needle in (
            "NVMTL_AIR_COMPILER_GFX_TEX_EXT",
            "nvmtl_air_nir_gfx_tex_ext_selected",
            "nvmtl_air_nir_gfx_tex_ext_enabled",
            "NVMTL_AIR_NIR_TEX_KIND_DEPTH_2D",
            "NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY",
            "AIR texture2d_array graphics descriptors are not supported at runtime (fail closed)",
            "AIR depth2d graphics descriptors are not supported at runtime (fail closed)",
            "AIR depth2d descriptors are not supported at runtime (fail closed)",
            "air_ll_mentions_texture2d_array_descriptor",
            "air_ll_mentions_depth2d_descriptor",
        ):
            self.assertIn(needle, lc, needle)
        for needle in ("NULLARC_AIR_NIR_SLOT_BASE_INSTANCE", "base_instance_sgpr_offset"):
            self.assertIn(needle, glc, needle)
        self.assertIn("base_instance_sgpr_offset", read(GFX_LAYOUT_H))
        # Graphics ABI v2 and Compute ABI v1 stay unchanged.
        self.assertIn("#define NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION       2u", ah)
        self.assertIn("#define NULLARC_AIR_NIR_ABI_VERSION 1u", ah)
        self.assertIn("AIR_NIR_FC_TYPE_FLOAT    = 33", read(TOOLS_ABI_H))
        self.assertIn("#define AIR_NIR_STAGE_FRAGMENT  3u", read(TOOLS_ABI_H))

    def test_kkext_build_and_abi_invariants(self):
        p = ROOT / "src" / "phxbringup" / "v2" / "PhxV2Tables.h"
        self.assertRegex(read(p), r"kKextBuild\s*=\s*36")
        self.assertNotRegex(read(p), r"kKextBuild\s*=\s*37")
        # Wave32 interlock constant untouched.
        self.assertIn("NVMTL_COMPUTE_WAVE_SIZE", read(ROOT / "src" / "nmplugin" / "nvmtl_wave_size.h"))

    def test_doc_needles(self):
        doc = read(DOC)
        for needle in (
            "Phase 18", "W16-NM1", "air.point_coord", "air.base_instance", "PT_SPRITE_TEX",
            "0x00020020", "air.sample_texture_2d", "is_lod", "bias", "offset",
            "texture2d_array", "depth2d", "NVMTL_AIR_COMPILER_GFX_TEX_EXT",
            "NVMTL_AIR_COMPILER_TEX=1", "TEXTURE_2D_ARRAY", "DEPTH_2D",
            "SLOT_BASE_INSTANCE", "nvmtl_air_nir_compile_graphics_g2_ex",
            "MTL_FC_INIT", "MRT3", "MRT4", "0x444", "0x4444",
            "Graphics ABI v2", "Compute ABI v1", "6 exported symbols",
            "3 `/usr/lib` dependencies", "libc++.1.dylib", "libSystem.B.dylib", "libz.1.dylib",
            "kKextBuild", "36", "strictly offline", "fail-closed", "Release", "Debug",
        ):
            self.assertIn(needle, doc, needle)

    def test_raw_privacy_audit(self):
        forbidden = [
            re.compile("/" + "Users/"),
            re.compile("Library/Caches/" + "nvmtl"),
            re.compile("air" + "cache"),
            re.compile("_ZN5" + "metal"),
            re.compile("@" + "_Z"),
            re.compile("postfix" + "Primary|prefix" + "Primary"),
        ]
        targets = [FRONTEND_C, INTERNAL_H, DYLIB_C, TOOLS_ABI_H, LOADER_C, LOADER_H, ABI_H,
                   GFX_LAYOUT_C, GFX_LAYOUT_H, LOADER_TEST_C, Path(__file__), DOC] + \
                  [FIXTURES / n for n in PHASE18_FIXTURES]
        for p in targets:
            txt = read(p)
            for pat in forbidden:
                self.assertIsNone(pat.search(txt), f"privacy violation {pat.pattern!r} in {p}")
        self.assertTrue((ROOT / ".github" / "scripts" / "privacy_audit.py").is_file())

    def test_fc_static_init_frontend_contract(self):
        """Wave 18A-2 (Item 270): real Apple AIR binds function constants through an air.static_init /
        llvm.global_ctors copy from the MTL_FC_INIT global into an internal program global. The front end must
        resolve that alias (specialized / optional-zero / required fail-closed) and refuse 1-bit memory loads."""
        fe = read(FRONTEND_C)
        for needle in (
            "air.static_init",
            "llvm.global_ctors",
            "collect_fc_static_init_aliases",
            "fc_by_global_or_alias",
            "fc_alias",
            "a 1-bit load from memory is not supported (fail closed)",
            "a 1-bit store to memory is not supported (fail closed)",
            "nir_imm_bool(&f->b, ptr.sym->const_bytes[ptr.sym_off] != 0)",
        ):
            self.assertIn(needle, fe, needle)
        self.assertIn("fc_by_global_or_alias(p, name)", fe)

    def test_wave18b_fc_matrix_contract(self):
        """Wave 18B (Item 272): offline FC matrix fixtures (scalar/vector types across VS+PS, multi-FC,
        is_function_constant_defined, compute stage, unsupported double/struct/array/matrix) plus loader
        fail-closed type guard and G1/G2 gate parity."""
        lc = read(LOADER_C)
        g1 = read(ROOT / "src" / "nmplugin" / "nvmtl_native_render_g1_runtime.c")
        ltc = read(LOADER_TEST_C)
        for needle in (
            "air_fc_type_name_supported",
            "air_fc_metadata_types_supported",
            "AIR function constant type '%.*s' is not supported at runtime (fail closed)",
            "AIR function constant metadata node %.*s is missing (fail closed)",
        ):
            self.assertIn(needle, lc, needle)
        self.assertIn("return nvmtl_air_nir_fc_selected(phase15_env, fc_env);", g1)
        for needle in ("test_wave18b_fc_gate_and_type_guard", "test_wave18b_fc_cache_key_distinctness"):
            self.assertIn(needle, ltc, needle)
        expected = {
            "phase18_gfx_vs_fc_types.ll": ["bool", "int", "uint", "float", "half", "float2", "float4"],
            "phase18_gfx_ps_fc_types.ll": ["bool", "int", "uint", "float", "half", "float2", "float4"],
            "phase18_gfx_ps_fc_multi.ll": ["bool", "float", "int", "float4"],
            "phase18_gfx_ps_fc_defined.ll": ["air.is_function_constant_defined", "i1 true", "i1 false"],
            "phase18_compute_fc_types.ll": ["!air.kernel", "bool", "int", "uint", "float", "half", "float2", "float4"],
            "phase18_fc_unsupported_double.ll": ['!"double"'],
            "phase18_fc_unsupported_struct.ll": ['!"struct.fcparams"'],
            "phase18_fc_unsupported_array.ll": ['!"float[4]"'],
            "phase18_fc_unsupported_matrix.ll": ['!"float2x2"'],
            "phase18_compute_fc_unsupported_double.ll": ['!"double"', "!air.kernel"],
        }
        for name, tokens in expected.items():
            p = FIXTURES / name
            self.assertTrue(p.is_file(), f"missing FC matrix fixture {name}")
            txt = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", txt, name)
            self.assertIn('target triple = "air64-apple-macosx15.0.0"', txt, name)
            self.assertIn("!air.function_constants", txt, name)
            for tok in tokens:
                self.assertIn(tok, txt, f"{name} missing {tok!r}")

    def test_loader_unit_suite(self):
        lb = ensure_loader_bin()
        r = run([str(lb)], env=clean_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("PASS", r.stdout)
        self.assertIn("no dlopen on default path", r.stdout)
        ltc = read(LOADER_TEST_C)
        for needle in (
            "test_phase18_selection_rules",
            "test_phase18_compute_depth2d_kind_validation",
            "test_phase18_graphics_binding_map_tex_kinds_and_sysvals",
            "test_phase18_graphics_texture_guard_relaxation",
            "test_phase18_base_instance_layout_contract",
            "--g2",
        ):
            self.assertIn(needle, ltc, needle)


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set")
class Phase18MesaIntegrationTests(unittest.TestCase):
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
        cases = [
            ("phase18_gfx_ps_point_coord.ll", "fragment", False, ("PASS", "interp=2", "ps_in_ctrl=00008002")),
            ("phase18_gfx_ps_point_coord_only.ll", "fragment", False, ("PASS", "interp=1", "ps_in_ctrl=00008001")),
            ("phase18_gfx_vs_base_instance.ll", "vertex", False,
             ("PASS", "user_sgpr=8", "params=1", "attr_ring=1")),
            ("phase18_gfx_ps_base_instance.ll", "fragment", False, ("PASS", "user_sgpr=1")),
            ("phase18_gfx_ps_tex2d_array.ll", "fragment", True, ("PASS", "tex=1")),
            ("phase18_gfx_ps_depth2d_compare.ll", "fragment", True, ("PASS", "tex=1")),
            ("phase18_gfx_ps_sample_lod.ll", "fragment", True, ("PASS", "tex=1")),
            ("phase18_gfx_vs_tex2d.ll", "vertex", True,
             ("PASS", "user_sgpr=6", "params=1", "attr_ring=1")),
            ("phase18_gfx_ps_mrt3.ll", "fragment", False,
             ("PASS", "col_fmt=00000444", "cb_mask=00000FFF")),
            ("phase18_gfx_ps_mrt4.ll", "fragment", False,
             ("PASS", "col_fmt=00004444", "cb_mask=0000FFFF")),
            ("phase18_tex2d_array_ops.ll", "compute", True, ("PASS", "store=1")),
            ("phase18_tex_depth2d_compare.ll", "compute", True, ("PASS", "store=1")),
        ]
        for name, stage, allow_tex, needles in cases:
            with self.subTest(fixture=name):
                r = run_phase1(FIXTURES / name, stage, allow_tex)
                out = r.stdout + r.stderr
                self.assertEqual(r.returncode, 0, out)
                self.assertEqual(r.stderr, "", out)
                for n in needles:
                    self.assertIn(n, out, f"{name}: missing {n!r}")

    def test_fixture_nir_lowering_markers(self):
        r = run_phase1(FIXTURES / "phase18_gfx_ps_point_coord.ll", "fragment", dump_nir=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        nir = r.stdout + r.stderr
        self.assertIn("load_interpolated_input_amd", nir)
        self.assertIn("ps_input_info_amd=1", nir)    # point_coord slot 1
        self.assertIn("ps_input_info_amd=33", nir)   # point_coord slot 1 component 1

        r = run_phase1(FIXTURES / "phase18_gfx_ps_sample_lod.ll", "fragment", True, dump_nir=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        nir = r.stdout + r.stderr
        self.assertIn("(bias)", nir)
        self.assertIn("(offset)", nir)
        self.assertIn("(lod)", nir)
        self.assertRegex(nir, r"\(float32\)tex ")
        self.assertRegex(nir, r"\(float32\)txl ")

        r = run_phase1(FIXTURES / "phase18_tex_depth2d_compare.ll", "compute", True, dump_nir=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        nir = r.stdout + r.stderr
        self.assertIn("(comparator)", nir)
        self.assertIn("txl", nir)

        r = run_phase1(FIXTURES / "phase18_gfx_ps_base_instance.ll", "fragment", dump_nir=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("load_scalar_arg_amd (base=0)", r.stdout + r.stderr)

    def test_loader_compile_metadata_contract(self):
        # point_coord slot: PT_SPRITE_TEX(1) | OFFSET(0x20) = 0x00020020; varying slot 0 unchanged.
        r = run([str(LOADER_BIN), "--compile-graphics",
                 str(FIXTURES / "phase18_gfx_ps_point_coord_only.ll"), "fragment", "--dump-isa"],
                env=gfx_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(st["ps_cntl_count"], "1", st)
        self.assertEqual(st["ps_cntl0"], "0x00020020", st)
        self.assertEqual(st["ps_in_ena"], "0x00000002", st)
        self.assertTrue(isa and isa[-1] == 0xBFB00000)

        r = run([str(LOADER_BIN), "--compile-graphics",
                 str(FIXTURES / "phase18_gfx_ps_point_coord.ll"), "fragment"],
                env=gfx_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, _, _ = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(st["ps_cntl_count"], "2", st)
        self.assertEqual(st["ps_cntl0"], "0x00000000", st)
        self.assertEqual(st["num_inputs"], "2", st)

        # base_instance VS pair / PS single word (n_scalars stays 0).
        r = run([str(LOADER_BIN), "--compile-graphics",
                 str(FIXTURES / "phase18_gfx_vs_base_instance.ll"), "vertex"],
                env=gfx_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, _, _ = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(st["user_sgprs"], "8", st)
        self.assertEqual(st["n_buffers"], "1", st)
        self.assertEqual(st["n_scalars"], "0", st)
        self.assertEqual(st["n_slots"], "2", st)
        self.assertEqual(st["attr_ring_sgpr"], "0x2", st)

        r = run([str(LOADER_BIN), "--compile-graphics",
                 str(FIXTURES / "phase18_gfx_ps_base_instance.ll"), "fragment"],
                env=gfx_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, _, _ = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(st["user_sgprs"], "1", st)
        self.assertEqual(st["n_scalars"], "0", st)
        self.assertEqual(st["n_slots"], "1", st)

        # MRT3 / MRT4 col_format and cb_mask.
        for name, col_fmt, cb_mask, outputs in (
            ("phase18_gfx_ps_mrt3.ll", "0x00000444", "0x00000FFF", "3"),
            ("phase18_gfx_ps_mrt4.ll", "0x00004444", "0x0000FFFF", "4"),
        ):
            r = run([str(LOADER_BIN), "--compile-graphics", str(FIXTURES / name), "fragment",
                     "--dump-isa"], env=gfx_env())
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            st, tel, isa = parse_gfx_output(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "0", st)
            self.assertEqual(st["col_fmt"], col_fmt, st)
            self.assertEqual(st["cb_mask"], cb_mask, st)
            self.assertEqual(st["num_outputs"], outputs, st)
            self.assertEqual(tel["graphics_compile_failures"], "0", tel)
            self.assertTrue(isa and isa[-1] == 0xBFB00000)

        # VS texture binding layout: Set-0 table [0:1] + attr ring [2:5].
        r = run([str(LOADER_BIN), "--compile-graphics",
                 str(FIXTURES / "phase18_gfx_vs_tex2d.ll"), "vertex", "--allow-textures"],
                env=gfx_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, _, _ = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(st["user_sgprs"], "6", st)
        self.assertEqual(st["desc_sgpr"], "0x0", st)
        self.assertEqual(st["attr_ring_sgpr"], "0x2", st)
        self.assertEqual(st["has_textures"], "1", st)
        self.assertEqual(st["n_textures"], "1", st)
        self.assertEqual(st["n_samplers"], "1", st)

    def test_loader_controlled_guard_relaxation(self):
        arr = FIXTURES / "phase18_gfx_ps_tex2d_array.ll"
        dep = FIXTURES / "phase18_gfx_ps_depth2d_compare.ll"

        # G2 default: texture2d_array and depth2d fail closed before dlopen.
        for fixture, msg in ((arr, "AIR texture2d_array graphics descriptors are not supported at runtime (fail closed)"),
                             (dep, "AIR depth2d graphics descriptors are not supported at runtime (fail closed)")):
            r = run([str(LOADER_BIN), "--compile-graphics", str(fixture), "fragment",
                     "--allow-textures", "--g2"],
                    env=gfx_env({"NVMTL_RENDER_G2_AIR_NIR": "1"}))
            self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
            st, tel, isa = parse_gfx_output(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "-6", st)
            self.assertEqual(st["reason_name"], "unsupported_feature", st)
            self.assertIn(msg, st.get("diag", ""), st)
            self.assertEqual(tel["graphics_unsupported_fallbacks"], "1", tel)
            self.assertEqual(tel["graphics_compile_failures"], "0", tel)
            self.assertEqual(tel["dlopen_ok"], "0", tel)
            self.assertIsNone(isa)

        # Explicit tokens admit both kinds to the real dylib on the G2 entry point.
        for token in ({"NVMTL_AIR_COMPILER_GFX_TEX_EXT": "1"}, {"NVMTL_AIR_COMPILER_TEX": "1"}):
            for fixture in (arr, dep):
                r = run([str(LOADER_BIN), "--compile-graphics", str(fixture), "fragment",
                         "--allow-textures", "--g2", "--dump-isa"],
                        env=gfx_env(dict(token, NVMTL_RENDER_G2_AIR_NIR="1")))
                self.assertEqual(r.returncode, 0, f"{token} {fixture}: {r.stdout}\n{r.stderr}")
                st, tel, isa = parse_gfx_output(r.stdout + r.stderr)
                self.assertEqual(st["rc"], "0", st)
                self.assertEqual(tel["graphics_hits"], "1", tel)
                self.assertEqual(tel["dlopen_ok"], "1", tel)
                self.assertTrue(isa and isa[-1] == 0xBFB00000)

        # Legacy Graphics ABI v2 compile: texture2d_array gated; depth2d keeps the Phase 13 contract.
        r = run([str(LOADER_BIN), "--compile-graphics", str(arr), "fragment", "--allow-textures"],
                env=gfx_env())
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, _ = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(st["reason_name"], "unsupported_feature", st)
        self.assertIn("AIR texture2d_array graphics descriptors are not supported at runtime (fail closed)",
                      st.get("diag", ""), st)
        self.assertEqual(tel["dlopen_ok"], "0", tel)
        r = run([str(LOADER_BIN), "--compile-graphics", str(arr), "fragment",
                 "--allow-textures", "--dump-isa"],
                env=gfx_env({"NVMTL_AIR_COMPILER_GFX_TEX_EXT": "1"}))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        r = run([str(LOADER_BIN), "--compile-graphics", str(dep), "fragment", "--allow-textures"],
                env=gfx_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

        # Compute: 2D-array and depth2d stay fail-closed without TEX=1 and compile with it.
        for fixture, tex_kind in ((FIXTURES / "phase18_tex2d_array_ops.ll", "2"),
                                  (FIXTURES / "phase18_tex_depth2d_compare.ll", "1")):
            r = run([str(LOADER_BIN), "--compile", str(fixture), "16", "16", "1", "--tex-flag"],
                    env=compute_env())
            self.assertNotEqual(r.returncode, 0, f"{fixture}: {r.stdout}")
            st, tel, _ = parse_compute_output(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "-6", st)
            self.assertEqual(tel["unsupported_fallbacks"], "1", tel)
            self.assertEqual(tel["dlopen_ok"], "0", tel)
            r = run([str(LOADER_BIN), "--compile", str(fixture), "16", "16", "1",
                     "--tex-flag", "--dump-isa"],
                    env=compute_env({"NVMTL_AIR_COMPILER_TEX": "1"}))
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            st, tel, isa = parse_compute_output(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "0", st)
            self.assertEqual(st["layout_valid"], "1", st)
            self.assertEqual(st["n_textures"], tex_kind, st)
            self.assertEqual(tel["hits"], "1", tel)
            self.assertTrue(isa and isa[-1] == 0xBFB00000)

        # Always-closed features stay fail-closed even with both tokens active on the G2 entry.
        closed_lls = [
            "define void @f() { ret void }\n; texture3d<float, access::sample>\n",
            "define void @f() { ret void }\n; texturecube<float, access::sample>\n",
            "define void @f() { ret void }\n; texture1d<float, access::sample>\n",
            "define void @f() { ret void }\n; texture2d_ms<float, access::read>\n",
            "define void @f() { ret void }\n; texture_buffer<float, access::read>\n",
            "define void @f() { ret void }\n; depth2d_array<float, access::sample>\n",
            "define void @f() { ret void }\n; array_ref<texture2d<float, sample>>\n",
            "define void @f() { ret void }\n; !\"air.indirect_argument\"\n",
            "define void @f() { ret void }\n; !\"air.patch\"\n",
            "define void @f() { ret void }\n; MTL_VISIBLE_FN_REF\n",
            "define void @f() { ret void }\n; call void @air.intersect.triangle()\n",
            "define void @f() { ret void }\n; !air.mesh = !{}\n",
        ]
        with tempfile.TemporaryDirectory() as td:
            for i, ll in enumerate(closed_lls):
                p = Path(td) / f"closed_{i}.ll"
                p.write_text(ll, encoding="utf-8")
                r = run([str(LOADER_BIN), "--compile-graphics", str(p), "fragment",
                         "--allow-textures", "--g2"],
                        env=gfx_env({"NVMTL_RENDER_G2_AIR_NIR": "1",
                                     "NVMTL_AIR_COMPILER_GFX_TEX_EXT": "1",
                                     "NVMTL_AIR_COMPILER_TEX": "1"}))
                self.assertNotEqual(r.returncode, 0, ll)
                st, tel, isa = parse_gfx_output(r.stdout + r.stderr)
                self.assertEqual(st["rc"], "-6", (ll, st))
                self.assertEqual(st["reason_name"], "unsupported_feature", (ll, st))
                self.assertEqual(tel["dlopen_ok"], "0", (ll, tel))
                self.assertEqual(tel["graphics_unsupported_fallbacks"], "1", (ll, tel))
                self.assertIsNone(isa)

    def test_fc_graphics_specialization_contract(self):
        vs = FIXTURES / "phase18_gfx_vs_fc.ll"
        ps = FIXTURES / "phase18_gfx_ps_fc.ll"

        def gfx_fc(fixture, stage, fc_args, env_extra, g2=False):
            argv = [str(LOADER_BIN), "--compile-graphics", str(fixture), stage, "--dump-isa"]
            if g2:
                argv.append("--g2")
            if fc_args:
                argv.append("--fc-metal=" + fc_args)
            return run(argv, env=gfx_env(env_extra))

        # Legacy loader FC path: required supplied -> specialized ISA differs per value.
        for fixture, stage, a, b in (
            (vs, "vertex", "0:3:2.5,1:53:1", "0:3:7.5,1:53:0"),
            (ps, "fragment", "0:3:2.5,1:3:0.25", "0:3:0.5,1:3:0.75"),
        ):
            r1 = gfx_fc(fixture, stage, a, {"NVMTL_AIR_COMPILER_FC": "1"})
            r2 = gfx_fc(fixture, stage, b, {"NVMTL_AIR_COMPILER_FC": "1"})
            self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
            self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
            st1, tel1, isa1 = parse_gfx_output(r1.stdout + r1.stderr)
            st2, tel2, isa2 = parse_gfx_output(r2.stdout + r2.stderr)
            self.assertEqual(st1["rc"], "0", st1)
            self.assertEqual(st2["rc"], "0", st2)
            self.assertEqual(tel1["graphics_hits"], "1", tel1)
            self.assertEqual(tel1["graphics_compile_failures"], "0", tel1)
            self.assertTrue(isa1 and isa1[-1] == 0xBFB00000)
            self.assertTrue(isa2 and isa2[-1] == 0xBFB00000)
            self.assertNotEqual(isa1, isa2, f"{fixture}: different FC values must produce distinct ISA")

        # G2 entry point nvmtl_air_nir_compile_graphics_g2_ex with G2 env only (no graphics compiler env).
        g2_env = {"NVMTL_RENDER_G2_AIR_NIR": "1", "NVMTL_AIR_COMPILER_FC": "1"}
        for fixture, stage, a, b in (
            (vs, "vertex", "0:3:2.5,1:53:1", "0:3:7.5,1:53:0"),
            (ps, "fragment", "0:3:2.5,1:3:0.25", "0:3:0.5,1:3:0.75"),
        ):
            r1 = gfx_fc(fixture, stage, a, g2_env, g2=True)
            r2 = gfx_fc(fixture, stage, b, g2_env, g2=True)
            self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
            self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
            st1, tel1, isa1 = parse_gfx_output(r1.stdout + r1.stderr)
            st2, tel2, isa2 = parse_gfx_output(r2.stdout + r2.stderr)
            self.assertEqual(st1["rc"], "0", st1)
            self.assertEqual(tel1["graphics_hits"], "1", tel1)
            self.assertEqual(tel1["dlopen_ok"], "1", tel1)
            self.assertTrue(isa1 and isa1[-1] == 0xBFB00000)
            self.assertNotEqual(isa1, isa2, f"g2 {fixture}: different FC values must produce distinct ISA")

        # Required FC missing -> fail closed (unsupported feature, zero hits, no ISA).
        for fixture, stage in ((vs, "vertex"), (ps, "fragment")):
            r = gfx_fc(fixture, stage, None, g2_env, g2=True)
            self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
            st, tel, isa = parse_gfx_output(r.stdout + r.stderr)
            self.assertEqual(st["rc"], "-6", st)
            self.assertEqual(st["reason_name"], "unsupported_feature", st)
            self.assertIn("is required but not specialized", st.get("diag", ""), st)
            self.assertEqual(tel["graphics_hits"], "0", tel)
            self.assertEqual(tel["graphics_unsupported_fallbacks"], "1", tel)
            self.assertEqual(tel["graphics_compile_failures"], "0", tel)
            self.assertIsNone(isa)

        # Wave 18C (Item 273): FC is graduated default-ON; exact FC=0 overrides PHASE15=1 and fails closed
        # pre-dlopen even for a module with optional-only metadata.
        r = gfx_fc(ps, "fragment", "0:3:2.5",
                   {"NVMTL_AIR_COMPILER_PHASE15": "1", "NVMTL_AIR_COMPILER_FC": "0"}, g2=False)
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "-6", st)
        self.assertEqual(st["reason_name"], "unsupported_feature", st)
        self.assertIn("AIR function constants graphics modules are not supported at runtime (fail closed)",
                      st.get("diag", ""), st)
        self.assertEqual(tel["dlopen_ok"], "0", tel)
        self.assertIsNone(isa)

        # FC unset (no PHASE15) admits the optional-only FC module by default (graduated Wave 18C contract).
        r = gfx_fc(ps, "fragment", "0:3:2.5", {}, g2=False)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_gfx_output(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(tel["graphics_hits"], "1", tel)
        self.assertTrue(isa and isa[-1] == 0xBFB00000)

        # Optional FC omitted -> deterministic default fold identical to explicit zero, distinct from nonzero.
        for fixture, stage, base_spec, explicit_zero, explicit_one in (
            (vs, "vertex", "0:3:2.5", "0:3:2.5,1:53:0", "0:3:2.5,1:53:1"),
            (ps, "fragment", "0:3:2.5", "0:3:2.5,1:3:0.0", "0:3:2.5,1:3:0.75"),
        ):
            r_omitted = gfx_fc(fixture, stage, base_spec, {"NVMTL_AIR_COMPILER_FC": "1"})
            r_zero = gfx_fc(fixture, stage, explicit_zero, {"NVMTL_AIR_COMPILER_FC": "1"})
            r_one = gfx_fc(fixture, stage, explicit_one, {"NVMTL_AIR_COMPILER_FC": "1"})
            self.assertEqual(r_omitted.returncode, 0, r_omitted.stdout + r_omitted.stderr)
            self.assertEqual(r_zero.returncode, 0, r_zero.stdout + r_zero.stderr)
            self.assertEqual(r_one.returncode, 0, r_one.stdout + r_one.stderr)
            _, _, isa_omitted = parse_gfx_output(r_omitted.stdout + r_omitted.stderr)
            _, _, isa_zero = parse_gfx_output(r_zero.stdout + r_zero.stderr)
            _, _, isa_one = parse_gfx_output(r_one.stdout + r_one.stderr)
            self.assertEqual(isa_omitted, isa_zero,
                             f"{fixture}: omitted optional FC must fold to explicit zero")
            self.assertNotEqual(isa_omitted, isa_one,
                                f"{fixture}: nonzero optional FC must change specialized ISA")

        # MTL_FC_INIT fixture shape + string spec specialization parity for the VS fixture.
        vs_txt = read(vs)
        self.assertIn("@fc_scale.MTL_FC_INIT_0_f", vs_txt)
        self.assertIn('section "air.fc_initializer"', vs_txt)
        self.assertIn("!air.function_constants", vs_txt)
        r_str = run([str(LOADER_BIN), "--compile-graphics", str(vs), "vertex", "--dump-isa",
                     "--fc-spec=scale=3.5;enable=true"],
                    env=gfx_env({"NVMTL_AIR_COMPILER_FC": "1"}))
        self.assertEqual(r_str.returncode, 0, r_str.stdout + r_str.stderr)
        r_typed = gfx_fc(vs, "vertex", "0:3:3.5,1:53:1", {"NVMTL_AIR_COMPILER_FC": "1"})
        self.assertEqual(r_typed.returncode, 0, r_typed.stdout + r_typed.stderr)
        _, _, isa_str = parse_gfx_output(r_str.stdout + r_str.stderr)
        _, _, isa_typed = parse_gfx_output(r_typed.stdout + r_typed.stderr)
        self.assertEqual(isa_str, isa_typed, "string FC spec must match typed FC spec")

        # FC spec provided for a module with no FC metadata fails closed.
        r_bad = run([str(LOADER_BIN), "--compile-graphics",
                     str(FIXTURES / "phase18_gfx_ps_mrt3.ll"), "fragment", "--fc-metal=0:3:1.0"],
                    env=gfx_env({"NVMTL_AIR_COMPILER_FC": "1"}))
        self.assertNotEqual(r_bad.returncode, 0, r_bad.stdout + r_bad.stderr)
        st, tel, _ = parse_gfx_output(r_bad.stdout + r_bad.stderr)
        self.assertEqual(st["rc"], "-6", st)
        self.assertEqual(tel["graphics_compile_failures"], "0", tel)

    def test_fc_static_init_and_i1_bool_contract(self):
        """Wave 18A-2 (Item 270): real Apple AIR function-constant indirection through air.static_init /
        llvm.global_ctors, required fail-closed through the alias, optional-zero fold, and load i1 handling."""
        staticinit = FIXTURES / "phase18_gfx_ps_fc_staticinit.ll"
        optional = FIXTURES / "phase18_gfx_ps_fc_staticinit_optional.ll"
        i1fx = FIXTURES / "phase18_gfx_ps_fc_i1.ll"
        i1runtime = FIXTURES / "phase18_gfx_ps_i1_runtime.ll"

        def gfx(fixture, fc_args, g2=False, env_extra=None):
            argv = [str(LOADER_BIN), "--compile-graphics", str(fixture), "fragment", "--dump-isa"]
            if g2:
                argv.append("--g2")
            if fc_args:
                argv.append("--fc-metal=" + fc_args)
            extra = {"NVMTL_AIR_COMPILER_FC": "1"}
            if g2:
                extra = {"NVMTL_RENDER_G2_AIR_NIR": "1", "NVMTL_AIR_COMPILER_FC": "1"}
            if env_extra is not None:
                extra = env_extra
            return run(argv, env=gfx_env(extra))

        for g2 in (False, True):
            # Required bool through static_init: false vs true must produce distinct specialized ISA.
            r0 = gfx(staticinit, "0:53:0", g2=g2)
            r1 = gfx(staticinit, "0:53:1", g2=g2)
            self.assertEqual(r0.returncode, 0, r0.stdout + r0.stderr)
            self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
            st0, tel0, isa0 = parse_gfx_output(r0.stdout + r0.stderr)
            st1, tel1, isa1 = parse_gfx_output(r1.stdout + r1.stderr)
            self.assertEqual(st0["rc"], "0", st0)
            self.assertEqual(st1["rc"], "0", st1)
            self.assertEqual(tel0["graphics_hits"], "1", tel0)
            self.assertEqual(tel1["graphics_hits"], "1", tel1)
            self.assertTrue(isa0 and isa0[-1] == 0xBFB00000)
            self.assertTrue(isa1 and isa1[-1] == 0xBFB00000)
            self.assertNotEqual(isa0, isa1,
                                f"static_init bool FC: false and true must produce distinct ISA (g2={g2})")

            # Required static_init bool omitted -> fail closed (not silently folded to false).
            rm = gfx(staticinit, None, g2=g2)
            self.assertNotEqual(rm.returncode, 0, rm.stdout + rm.stderr)
            stm, telm, isam = parse_gfx_output(rm.stdout + rm.stderr)
            self.assertEqual(stm["rc"], "-6", stm)
            self.assertEqual(stm["reason_name"], "unsupported_feature", stm)
            self.assertIn("is required but not specialized", stm.get("diag", ""), stm)
            self.assertEqual(telm["graphics_hits"], "0", telm)
            self.assertIsNone(isam)

            # Optional static_init bool: omitted == explicit zero, != explicit one.
            ro = gfx(optional, None, g2=g2)
            rz = gfx(optional, "0:53:0", g2=g2)
            r1o = gfx(optional, "0:53:1", g2=g2)
            for r in (ro, rz, r1o):
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            _, _, isa_o = parse_gfx_output(ro.stdout + ro.stderr)
            _, _, isa_z = parse_gfx_output(rz.stdout + rz.stderr)
            _, _, isa_1o = parse_gfx_output(r1o.stdout + r1o.stderr)
            self.assertEqual(isa_o, isa_z,
                             f"optional static_init FC omitted must fold to false (g2={g2})")
            self.assertNotEqual(isa_o, isa_1o,
                                f"optional static_init FC true must change ISA (g2={g2})")

            # Direct `load i1` bool function constant: folds cleanly, distinct ISA, no crash.
            ri0 = gfx(i1fx, "0:53:0", g2=g2)
            ri1 = gfx(i1fx, "0:53:1", g2=g2)
            self.assertEqual(ri0.returncode, 0, ri0.stdout + ri0.stderr)
            self.assertEqual(ri1.returncode, 0, ri1.stdout + ri1.stderr)
            sti0, _, isai0 = parse_gfx_output(ri0.stdout + ri0.stderr)
            sti1, _, isai1 = parse_gfx_output(ri1.stdout + ri1.stderr)
            self.assertEqual(sti0["rc"], "0", sti0)
            self.assertEqual(sti1["rc"], "0", sti1)
            self.assertNotEqual(isai0, isai1, f"i1 bool FC false vs true must differ (g2={g2})")
            self.assertEqual(isai0, isa0)
            self.assertEqual(isai1, isa1)

            # Non-constant i1 load: fail closed cleanly, no crash.
            rr = gfx(i1runtime, None, g2=g2)
            self.assertNotEqual(rr.returncode, 0, rr.stdout + rr.stderr)
            strr, telr, isar = parse_gfx_output(rr.stdout + rr.stderr)
            self.assertEqual(strr["rc"], "-6", strr)
            self.assertEqual(strr["reason_name"], "unsupported_feature", strr)
            self.assertIn("1-bit load", strr.get("diag", ""), strr)
            self.assertIsNone(isar)

        # FC=0 must override PHASE15=1: static_init module fails closed before dlopen.
        rfc0 = gfx(staticinit, "0:53:1",
                   env_extra={"NVMTL_AIR_COMPILER_PHASE15": "1", "NVMTL_AIR_COMPILER_FC": "0"})
        self.assertNotEqual(rfc0.returncode, 0, rfc0.stdout + rfc0.stderr)
        stfc0, telfc0, isafc0 = parse_gfx_output(rfc0.stdout + rfc0.stderr)
        self.assertEqual(stfc0["rc"], "-6", stfc0)
        self.assertEqual(stfc0["reason_name"], "unsupported_feature", stfc0)
        self.assertEqual(telfc0["dlopen_ok"], "0", telfc0)
        self.assertIsNone(isafc0)

        # Direct dylib parity: the static_init AIR without a specialization fails closed through the alias.
        dd = compile_graphics_direct(DYLIB, staticinit, 3, False)
        self.assertNotEqual(dd["rc"], 0, dd)
        self.assertIn("is required but not specialized", dd["diag"], dd)

    def test_direct_dylib_fixtures_and_layouts(self):
        cases = [
            ("phase18_gfx_ps_point_coord.ll", 3, False, {
                "num_inputs": 2, "spi_ps_input_cntl_count": 2,
                "ps_cntl": [0x00000000, 0x00020020],
                "spi_ps_input_ena": 0x00000002, "user_sgprs": 0,
            }),
            ("phase18_gfx_ps_point_coord_only.ll", 3, False, {
                "num_inputs": 1, "spi_ps_input_cntl_count": 1,
                "ps_cntl": [0x00020020], "spi_ps_input_ena": 0x00000002, "user_sgprs": 0,
            }),
            ("phase18_gfx_vs_base_instance.ll", 2, False, {
                "user_sgprs": 8, "n_buffers": 1, "n_scalars": 0, "n_arg_slots": 2,
                "attr_ring_sgpr": 2, "vs_param_exports": 1, "vs_has_attr_ring": 1,
                "slots": [(0, 0, 0, 2), (4, 0, 6, 2)],
            }),
            ("phase18_gfx_ps_base_instance.ll", 3, False, {
                "user_sgprs": 1, "n_buffers": 0, "n_scalars": 0, "n_arg_slots": 1,
                "slots": [(4, 0, 0, 1)],
            }),
            ("phase18_gfx_ps_mrt3.ll", 3, False, {
                "num_outputs": 3, "spi_shader_col_format": 0x00000444, "cb_shader_mask": 0x00000FFF,
            }),
            ("phase18_gfx_ps_mrt4.ll", 3, False, {
                "num_outputs": 4, "spi_shader_col_format": 0x00004444, "cb_shader_mask": 0x0000FFFF,
            }),
            ("phase18_gfx_ps_tex2d_array.ll", 3, True, {
                "has_textures": 1, "n_textures": 1, "n_samplers": 1, "user_sgprs": 2, "desc_sgpr": 0,
            }),
            ("phase18_gfx_ps_depth2d_compare.ll", 3, True, {
                "has_textures": 1, "n_textures": 1, "n_samplers": 1, "user_sgprs": 2, "desc_sgpr": 0,
            }),
            ("phase18_gfx_ps_sample_lod.ll", 3, True, {
                "has_textures": 1, "n_textures": 1, "n_samplers": 1, "user_sgprs": 2,
            }),
            ("phase18_gfx_vs_tex2d.ll", 2, True, {
                "has_textures": 1, "n_textures": 1, "n_samplers": 1, "user_sgprs": 6,
                "desc_sgpr": 0, "attr_ring_sgpr": 2, "vs_param_exports": 1, "vs_has_attr_ring": 1,
            }),
        ]
        for name, stage, allow_tex, expected in cases:
            with self.subTest(fixture=name):
                info = compile_graphics_direct(DYLIB, FIXTURES / name, stage, allow_tex)
                self.assertEqual(info["rc"], 0, f"{name}: {info['diag']}")
                self.assertEqual(info["reason"], 0, info)
                self.assertEqual(info["struct_size"], info["expected_struct_size"])
                self.assertEqual(info["abi_version"], 2)
                self.assertEqual(info["stage"], stage)
                self.assertEqual(info["wave_size"], 32)
                self.assertEqual(info["last_word"], 0xBFB00000)
                for k, v in expected.items():
                    self.assertEqual(info[k], v, f"{name}: {k} got {info[k]!r} expected {v!r}")

    def test_loader_phase1_isa_parity(self):
        cases = [
            ("phase18_gfx_ps_point_coord.ll", "fragment", False),
            ("phase18_gfx_ps_point_coord_only.ll", "fragment", False),
            ("phase18_gfx_vs_base_instance.ll", "vertex", False),
            ("phase18_gfx_ps_base_instance.ll", "fragment", False),
            ("phase18_gfx_ps_tex2d_array.ll", "fragment", True),
            ("phase18_gfx_ps_depth2d_compare.ll", "fragment", True),
            ("phase18_gfx_ps_sample_lod.ll", "fragment", True),
            ("phase18_gfx_vs_tex2d.ll", "vertex", True),
            ("phase18_gfx_ps_mrt3.ll", "fragment", False),
            ("phase18_gfx_ps_mrt4.ll", "fragment", False),
        ]
        for name, stage, allow_tex in cases:
            with self.subTest(fixture=name):
                argv = [str(LOADER_BIN), "--compile-graphics", str(FIXTURES / name), stage, "--dump-isa"]
                if allow_tex:
                    argv.append("--allow-textures")
                env_extra = {"NVMTL_AIR_COMPILER_GFX_TEX_EXT": "1"} if name in (
                    "phase18_gfx_ps_tex2d_array.ll", "phase18_gfx_ps_depth2d_compare.ll") else None
                r = run(argv, env=gfx_env(env_extra))
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                _, _, load_isa = parse_gfx_output(r.stdout + r.stderr)
                p1 = run_phase1(FIXTURES / name, stage, allow_tex)
                self.assertEqual(p1.returncode, 0, p1.stdout + p1.stderr)
                m = re.search(r"---- ISA \((\d+) dwords\) ----\s*\n((?:0x[0-9A-Fa-f]+,?\s*)+)", p1.stdout)
                self.assertIsNotNone(m, p1.stdout)
                p1_isa = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{8})", m.group(2))]
                self.assertEqual(load_isa, p1_isa, f"{name}: loader/phase1 ISA mismatch")

    def test_release_debug_dylib_parity(self):
        if not MESA_DBG or not (MESA_DBG / "src" / "compiler" / "nir" / "libnir.a").is_file():
            self.skipTest("no Debug Mesa build present")
        dbg_dylib = OUT_DIR / "libnullarc_air_nir_dbg.dylib"
        r = run(["sh", str(DYLIB_BUILD), str(dbg_dylib)],
                env=clean_env({"MESA_BUILD": str(MESA_DBG)}))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        nm = subprocess.run(["nm", "-gU", str(dbg_dylib)], capture_output=True, text=True)
        exports = {p.split()[-1] for p in nm.stdout.splitlines()
                   if p.split() and p.split()[-1].startswith("_nullarc")}
        self.assertEqual(exports, EXPECTED_SYMBOLS)

        cases = [
            ("phase18_gfx_ps_point_coord.ll", 3, False),
            ("phase18_gfx_ps_point_coord_only.ll", 3, False),
            ("phase18_gfx_vs_base_instance.ll", 2, False),
            ("phase18_gfx_ps_base_instance.ll", 3, False),
            ("phase18_gfx_ps_mrt3.ll", 3, False),
            ("phase18_gfx_ps_mrt4.ll", 3, False),
            ("phase18_gfx_ps_tex2d_array.ll", 3, True),
            ("phase18_gfx_ps_depth2d_compare.ll", 3, True),
            ("phase18_gfx_ps_sample_lod.ll", 3, True),
            ("phase18_gfx_vs_tex2d.ll", 2, True),
        ]
        for name, stage, allow_tex in cases:
            rel = compile_graphics_direct(DYLIB, FIXTURES / name, stage, allow_tex)
            dbg = compile_graphics_direct(dbg_dylib, FIXTURES / name, stage, allow_tex)
            self.assertEqual(dbg["rc"], 0, f"{name}: {dbg['diag']}")
            self.assertEqual(dbg["reason"], 0)
            for key in ("instructions", "vgprs", "sgprs", "isa_bytes", "isa_sha", "user_sgprs",
                        "desc_sgpr", "attr_ring_sgpr", "n_buffers", "n_scalars", "n_arg_slots",
                        "slots", "spi_ps_input_cntl_count", "ps_cntl", "spi_shader_col_format",
                        "cb_shader_mask", "last_word"):
                self.assertEqual(dbg[key], rel[key], f"{name}: {key} differs Release vs Debug")

        # FC-specialized graphics compile parity through the loader with each dylib.
        for name, stage in (("phase18_gfx_vs_fc.ll", "vertex"), ("phase18_gfx_ps_fc.ll", "fragment")):
            fc = "0:3:2.5,1:53:1" if stage == "vertex" else "0:3:2.5,1:3:0.25"
            r_rel = run([str(LOADER_BIN), "--compile-graphics", str(FIXTURES / name), stage,
                         "--g2", "--dump-isa", "--fc-metal=" + fc],
                        env=gfx_env({"NVMTL_RENDER_G2_AIR_NIR": "1",
                                     "NVMTL_AIR_COMPILER_FC": "1"}, dylib=DYLIB))
            r_dbg = run([str(LOADER_BIN), "--compile-graphics", str(FIXTURES / name), stage,
                         "--g2", "--dump-isa", "--fc-metal=" + fc],
                        env=gfx_env({"NVMTL_RENDER_G2_AIR_NIR": "1",
                                     "NVMTL_AIR_COMPILER_FC": "1"}, dylib=dbg_dylib))
            self.assertEqual(r_rel.returncode, 0, r_rel.stdout + r_rel.stderr)
            self.assertEqual(r_dbg.returncode, 0, r_dbg.stdout + r_dbg.stderr)
            st_rel, _, isa_rel = parse_gfx_output(r_rel.stdout + r_rel.stderr)
            st_dbg, _, isa_dbg = parse_gfx_output(r_dbg.stdout + r_dbg.stderr)
            self.assertEqual(st_rel["rc"], "0", st_rel)
            self.assertEqual(st_dbg["rc"], "0", st_dbg)
            self.assertEqual(isa_rel, isa_dbg, f"{name}: FC ISA differs Release vs Debug")

    def test_dual_tree_direct_parity_with_dbg_env(self):
        # Only runs when the environment explicitly points at the Debug tree (MESA_BUILD ends with build-dbg).
        if not Path(MESA_BUILD).name.endswith("build-dbg"):
            self.skipTest("Release MESA_BUILD in use; Debug parity covered by test_release_debug_dylib_parity")


if __name__ == "__main__":
    unittest.main(verbosity=2)
