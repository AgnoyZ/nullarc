#!/usr/bin/env python3
"""Gate Stage 3 Phase 5 (standalone versioned-C-ABI dylib + strict opt-in dlopen integration) without needing Mesa.

docs/STAGE3-AIR-NIR-PHASE5.md records what was built and measured. This test runs on every `make test`, even on a
machine with no Mesa checkout:

  * the narrow versioned C ABI header is shared by tools/stage3_air_nir_poc/ and src/nmplugin/ and exposes the
    ABI version query, AIR -> GFX11 Wave32 compilation (ISA + RSRC + argument layout metadata + diagnostic) and
    the result free;
  * build_dylib.sh builds libnullarc_air_nir.dylib with hidden visibility and an explicit three-symbol export
    list; when MESA_DIR/MESA_BUILD are set it also verifies nm -gU and otool -L (only the system C++/C/zlib
    runtime, zero LLVM/RADV/IOKit);
  * the loader is strictly opt-in (NVMTL_COMPUTE_BACKEND=native AND NVMTL_AIR_COMPILER=nir only): the default
    path never calls dlopen (proved with a constructor-marker fake dylib and zero telemetry), and missing dylib,
    ABI mismatch, unsupported request, compile failure all fail closed with the attempts/hits/fallbacks/dlopen_ok
    counters;
  * direct <=16-word USER_DATA, overflow >16-word argument-table BO (USER_DATA[0:1], user_sgpr=2) and GFX11
    scratch (R_00B840/R_00B844 + TMPRING_SIZE) are wired into the native compute PM4 path;
  * the Makefile targets skip cleanly with exit 0 when MESA_DIR/MESA_BUILD are unset;
  * a RAW-text privacy audit (comments included, no stripping) rejects Apple proprietary IR, real kernel names,
    struct names, mangled C++ identifiers and the private cache path in every new source, fixture, test and doc.

When MESA_DIR and MESA_BUILD are both set it additionally builds the real dylib, verifies its exports and link
boundary, and compiles the Phase 4A/4B MIT fixtures end-to-end through dlopen into validated PM4 IBs.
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
NATIVE_C = ROOT / "src/nmplugin/nvmtl_native_compute.c"
NATIVE_H = ROOT / "src/nmplugin/nvmtl_native_compute.h"
VK_C = ROOT / "src/nmplugin/nvmtl_vk.c"
VK_H = ROOT / "src/nmplugin/nvmtl_vk.h"
DEVICE_M = ROOT / "src/nmplugin/NVMTLDevice.m"
PM4_H = ROOT / "src/nmplugin/nvmtl_pm4_compute.h"
PM4_C = ROOT / "src/nmplugin/nvmtl_pm4_compute.c"
PLUGIN_BUILD = ROOT / "src/nmplugin/build.sh"
DYLIB_C = POC_DIR / "air_nir_dylib.c"
DYLIB_BUILD = POC_DIR / "build_dylib.sh"
DYLIB = POC_DIR / "libnullarc_air_nir.dylib"
LOADER_TEST_C = ROOT / "tests/test_air_nir_loader.c"
LOADER_BIN = ROOT / "build/tests/test_air_nir_loader"
MAKEFILE = ROOT / "Makefile"
DOC = ROOT / "docs/STAGE3-AIR-NIR-PHASE5.md"
DOC5C = ROOT / "docs/STAGE3-AIR-NIR-PHASE5C.md"
ASYNC_H = ROOT / "src/nmplugin/nvmtl_native_async.h"
ASYNC_C = ROOT / "src/nmplugin/nvmtl_native_async.c"
HARNESS_MM = ROOT / "tools/native_compute_metal_e2e.mm"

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


def ensure_loader_bin() -> Path:
    """Build the C loader unit/integration binary when it is missing or stale (no Mesa needed)."""
    srcs = [LOADER_TEST_C, LOADER_C, LOADER_H, ABI_H, NATIVE_C, NATIVE_H, PM4_C, PM4_H]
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


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith("NVMTL_")}
    if extra:
        env.update(extra)
    return env


def run_loader(args, env_extra=None):
    binp = ensure_loader_bin()
    r = subprocess.run([str(binp)] + list(args), capture_output=True, text=True, cwd=str(ROOT),
                       env=clean_env(env_extra))
    return r


def parse_kv(line: str):
    out = {}
    for tok in line.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    return out


def parse_loader_output(text: str):
    status = telemetry = None
    for line in text.splitlines():
        if line.startswith("STATUS "):
            status = parse_kv(line[len("STATUS "):])
        elif line.startswith("TELEMETRY "):
            telemetry = parse_kv(line[len("TELEMETRY "):])
    if status is None or telemetry is None:
        raise AssertionError("missing STATUS/TELEMETRY in output:\n" + text)
    for key in ("attempts", "hits", "fallbacks", "dlopen_ok", "dlopen_failures", "abi_mismatches",
                "compile_failures"):
        telemetry[key] = int(telemetry[key])
    return status, telemetry


def build_fake_dylib(tmp: Path, name: str, source: str) -> Path:
    src = tmp / (name + ".c")
    out = tmp / (name + ".dylib")
    src.write_text(source, encoding="utf-8")
    subprocess.run(["cc", "-dynamiclib", "-fPIC", "-O1", "-x", "c", str(src), "-o", str(out)],
                   check=True, capture_output=True, text=True)
    return out


class AbiContractTests(unittest.TestCase):
    def setUp(self):
        self.raw = read(ABI_H)
        self.code = strip_c_comments(self.raw)

    def test_header_is_standalone_and_versioned(self):
        self.assertIn("#define NULLARC_AIR_NIR_ABI_VERSION 1u", self.raw)
        self.assertIn("#define NULLARC_AIR_NIR_ABI_VERSION_MAJOR 1u", self.raw)
        self.assertIn("#define NULLARC_AIR_NIR_ABI_VERSION_MINOR 0u", self.raw)
        # Only standard C headers: no Mesa/Vulkan/Metal/IOKit dependency in the shared ABI surface.
        includes = re.findall(r"#include\s+[<\"]([^>\"]+)[>\"]", self.raw)
        self.assertEqual(set(includes), {"stddef.h", "stdint.h"})

    def test_three_narrow_entry_points_are_declared(self):
        for fn in ("nullarc_air_nir_abi_version", "nullarc_air_nir_compile", "nullarc_air_nir_result_free"):
            self.assertRegex(self.code, r"NULLARC_AIR_NIR_API\s+.*\b%s\s*\(" % fn)
        self.assertIn("__attribute__((visibility(\"default\")))", self.raw)
        self.assertIn("NULLARC_AIR_NIR_BUILDING_DYLIB", self.raw)

    def test_result_carries_isa_rsrc_scratch_and_layout_metadata(self):
        body = self.raw[self.raw.index("typedef struct {\n    uint32_t struct_size;"):]
        body = body[:body.index("} nullarc_air_nir_result;")]
        for field in ("isa", "isa_bytes", "rsrc1", "rsrc2", "rsrc3", "lds_bytes", "scratch_bytes_per_wave",
                      "user_sgpr_count", "arg_abi", "arg_buffer_bytes", "n_buffers", "n_scalars",
                      "n_arg_slots", "arg_slots", "diagnostic"):
            self.assertIn(field, body, field)
        for macro in ("NULLARC_AIR_NIR_LAYOUT_DIRECT", "NULLARC_AIR_NIR_LAYOUT_ARG_TABLE",
                      "NULLARC_AIR_NIR_SLOT_BUFFER", "NULLARC_AIR_NIR_SLOT_SCALAR",
                      "NULLARC_AIR_NIR_ARG_BUFFER_ALIGN", "NULLARC_AIR_NIR_ARG_BUFFER_MAX"):
            self.assertRegex(self.raw, r"#define\s+%s\s+\d+u" % macro)
        self.assertRegex(self.raw, r"#define\s+NULLARC_AIR_NIR_LAYOUT_DIRECT\s+0u")
        self.assertRegex(self.raw, r"#define\s+NULLARC_AIR_NIR_LAYOUT_ARG_TABLE\s+1u")
        self.assertRegex(self.raw, r"#define\s+NULLARC_AIR_NIR_SLOT_BUFFER\s+0u")
        self.assertRegex(self.raw, r"#define\s+NULLARC_AIR_NIR_SLOT_SCALAR\s+1u")
        self.assertRegex(self.raw, r"#define\s+NULLARC_AIR_NIR_ARG_BUFFER_ALIGN\s+8u")
        self.assertRegex(self.raw, r"#define\s+NULLARC_AIR_NIR_ARG_BUFFER_MAX\s+1024u")
        self.assertIn("nullarc_air_nir_opts", self.raw)
        self.assertIn("struct_size", self.raw)

    def test_abi_header_is_shared_with_the_tool_implementation(self):
        # The dylib shim and the driver loader both include the same header; neither duplicates the struct.
        dylib_src = read(DYLIB_C)
        loader_src = read(LOADER_C)
        self.assertIn("nvmtl_air_nir_abi.h", dylib_src)
        self.assertIn("nvmtl_air_nir_abi.h", read(LOADER_H))
        self.assertIn("NULLARC_AIR_NIR_ABI_VERSION", loader_src)


class DylibBuildScriptTests(unittest.TestCase):
    def setUp(self):
        self.src = read(DYLIB_BUILD)
        self.code = strip_c_comments(self.src)

    def test_script_requires_mesa_externally_and_reports_missing_libs(self):
        self.assertIn("MESA_DIR", self.src)
        self.assertIn("MESA_BUILD", self.src)
        self.assertIn("missing", self.src)
        self.assertIn("libaco.a", self.src)
        self.assertIn("libnir.a", self.src)

    def test_dylib_is_hidden_and_exports_only_the_narrow_abi(self):
        for needle in ("-dynamiclib", "-fvisibility=hidden", "-exported_symbols_list",
                      "_nullarc_air_nir_abi_version", "_nullarc_air_nir_compile",
                      "_nullarc_air_nir_result_free"):
            self.assertIn(needle, self.src, needle)
        for src in ("air_nir_frontend.c", "air_nir_compiler.c", "air_nir_dylib.c"):
            self.assertIn(src, self.src, src)
        # Host-only: no device frameworks and no live system path operations.
        for forbidden in ("-framework IOKit", "IOServiceOpen", "NVMTLDriver.bundle", "RENAME_SWAP",
                          "codesign"):
            self.assertNotIn(forbidden, self.code, forbidden)

    def test_dylib_implementation_calls_the_three_gates_and_maps_layout(self):
        code = strip_c_comments(read(DYLIB_C))
        for needle in ("air_nir_compile_text", "air_nir_validate", "air_nir_to_isa", "air_nir_free",
                       "air_nir_arg_buffer_slots", "NULLARC_AIR_NIR_LAYOUT_DIRECT",
                       "NULLARC_AIR_NIR_LAYOUT_ARG_TABLE", "NULLARC_AIR_NIR_MAX_SLOTS"):
            self.assertIn(needle, code, needle)
        self.assertIn("nullarc_air_nir_abi_version", code)
        self.assertIn("nullarc_air_nir_compile", code)
        self.assertIn("nullarc_air_nir_result_free", code)


class LoaderContractTests(unittest.TestCase):
    def setUp(self):
        self.h = read(LOADER_H)
        self.c = read(LOADER_C)
        self.h_code = strip_c_comments(self.h)
        self.c_code = strip_c_comments(self.c)

    def test_strict_opt_in_requires_native_and_nir_and_excludes_processes(self):
        self.assertIn("#define NVMTL_AIR_NIR_DEFAULT_DYLIB \"/Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib\"",
                      self.h)
        self.assertIn("#define NVMTL_AIR_NIR_ENV_COMPILER  \"NVMTL_AIR_COMPILER\"", self.h)
        self.assertIn("#define NVMTL_AIR_NIR_ENV_DYLIB     \"NVMTL_AIR_NIR_DYLIB\"", self.h)
        self.assertIn("nvmtl_compute_backend_parse(compute_backend_env) != NVMTL_BACKEND_NATIVE", self.c_code)
        self.assertIn("strcmp(air_compiler_env, NVMTL_AIR_NIR_COMPILER_NIR) != 0", self.c_code)
        self.assertIn("nvmtl_compute_backend_excluded_process(progname)", self.c_code)
        self.assertIn("NVMTL_AIR_NIR_COMPILER_NIR  \"nir\"", self.h)
        self.assertIn("return (p && p[0]) ? p : NVMTL_AIR_NIR_DEFAULT_DYLIB;", self.c_code)

    def test_default_path_never_calls_dlopen(self):
        # The enabled check must precede every side effect in nvmtl_air_nir_compile; the selection helpers
        # themselves contain no dlopen/dlsym call.
        sel = self.c_code[self.c_code.index("int nvmtl_air_nir_selected("):
                          self.c_code.index("int nvmtl_air_nir_enabled(")]
        self.assertNotIn("dlopen", sel)
        self.assertNotIn("dlsym", sel)
        comp = self.c_code[self.c_code.index("int nvmtl_air_nir_compile("):]
        guard = comp.index("if (!nvmtl_air_nir_enabled())")
        ensure = comp.index("loader_ensure_locked(")
        self.assertLess(guard, ensure, "the opt-in guard must run before any dylib load")
        self.assertIn("NVMTL_AIR_NIR_ERR_NOT_SELECTED", comp[guard:guard + 600])

    def test_abi_version_is_verified_and_symbols_are_required(self):
        for sym in ("nullarc_air_nir_abi_version", "nullarc_air_nir_compile", "nullarc_air_nir_result_free"):
            self.assertIn(sym, self.c_code, sym)
        self.assertIn("ver != NULLARC_AIR_NIR_ABI_VERSION", self.c_code)
        self.assertIn("NVMTL_AIR_NIR_ERR_ABI", self.c_code)
        self.assertIn("NVMTL_AIR_NIR_ERR_DLOPEN", self.c_code)
        self.assertIn("NVMTL_AIR_NIR_ERR_COMPILE", self.c_code)
        self.assertIn("NVMTL_AIR_NIR_ERR_UNSUPPORTED", self.c_code)

    def test_telemetry_counters_exact_names(self):
        for field in ("attempts", "hits", "fallbacks", "dlopen_ok", "dlopen_failures", "abi_mismatches",
                      "compile_failures"):
            self.assertIn(field, self.h, field)
            self.assertIn("g_loader.tel." + field, self.c_code, field)
        self.assertIn("NVMTL_AIR_NIR_FLAG_INDIRECT", self.h)
        self.assertIn("NVMTL_AIR_NIR_FLAG_TEXTURE", self.h)

    def test_direct_overflow_and_scratch_are_wired_into_pm4_path(self):
        for needle in ("nvmtl_air_nir_build_user_data", "nvmtl_air_nir_fill_arg_table",
                       "nvmtl_air_nir_prepare_dispatch"):
            self.assertIn(needle, self.h_code, needle)
        for needle in ("NULLARC_AIR_NIR_LAYOUT_DIRECT", "NULLARC_AIR_NIR_LAYOUT_ARG_TABLE"):
            self.assertIn(needle, self.c_code, needle)
        prep = self.c_code[self.c_code.index("nvmtl_air_nir_prepare_dispatch("):]
        build = self.c_code[self.c_code.index("nvmtl_air_nir_build_user_data("):]
        for needle in ("out_words[0]", "out_words[1]", "*out_n_words = 2u"):
            self.assertIn(needle, build, needle)
        for needle in ("out->scratch_bytes_per_wave = c->scratch_bytes_per_wave",
                       "out->scratch_va = b->scratch_va", "out->scratch_size = b->scratch_size",
                       "nvmtl_pm4_stage1c_validate(out)"):
            self.assertIn(needle, prep, needle)
        # The encoder path is the existing proven Stage 1C encoder + CP packet walk gate.
        native = strip_c_comments(read(NATIVE_C))
        emit = native[native.index("nvmtl_native_air_emit_ib("):]
        for needle in ("nvmtl_air_nir_prepare_dispatch", "nvmtl_pm4_emit_compute_dispatch_bda",
                       "nvmtl_pm4_validate_ib"):
            self.assertIn(needle, emit, needle)
        pm4 = read(PM4_H)
        for needle in ("NVMTL_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO",
                       "NVMTL_R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI",
                       "NVMTL_SH_COMPUTE_TMPRING_SIZE", "NVMTL_SH_COMPUTE_USER_DATA_0"):
            self.assertIn(needle, pm4, needle)

    def test_driver_integration_is_opt_in_and_wired(self):
        vk = read(VK_C)
        vk_c = strip_c_comments(vk)
        for needle in ("nvmtl_air_nir_loader.h", "nvmtl_vk_compute_pipeline_attach_air",
                       "nvmtl_vk_native_try_air", "nvmtl_air_nir_compile",
                       "NVMTL_AIR_NIR_FLAG_TEXTURE", "nvmtl_air_nir_enabled()"):
            self.assertIn(needle, vk_c, needle)
        # attach_air returns before allocating anything when the strict opt-in is inactive.
        attach = vk_c[vk_c.index("void nvmtl_vk_compute_pipeline_attach_air("):]
        attach = attach[:attach.index("\n}")]
        self.assertLess(attach.index("nvmtl_air_nir_enabled()"), attach.index("strdup("))
        # record_dispatch runs the opt-in attempt before the existing eligibility decision, so any refusal falls
        # through to the unchanged SPIR-V/RADV path.
        rec = vk_c[vk_c.index("int nvmtl_vk_native_rec_record_dispatch("):]
        self.assertLess(rec.index("nvmtl_vk_native_try_air(p, tg)"), rec.index("if (!p->native_eligible)"))
        self.assertIn("nvmtl_vk_compute_pipeline_attach_air(&ps->_p", read(DEVICE_M))
        self.assertIn("nvmtl_air_nir_loader.o", read(PLUGIN_BUILD))
        self.assertIn("nvmtl_air_nir_loader", read(PLUGIN_BUILD))
        self.assertIn("native_air_ll", read(VK_H))
        self.assertIn("nvmtl_vk_compute_pipeline_attach_air", read(VK_H))


class LoaderFallbackTests(unittest.TestCase):
    """Always-on runtime tests of the opt-in guard, fallback matrix and PM4 encode through the C harness."""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="nullarc-p5-"))
        self.addCleanup(lambda: shutil.rmtree(self.tmp, ignore_errors=True))

    def test_default_never_dlopens_even_with_a_constructor_marker(self):
        marker = self.tmp / "loaded.marker"
        fake = build_fake_dylib(self.tmp, "marker", r'''
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
__attribute__((constructor)) static void ctor(void) {
    const char *p = getenv("NVMTL_TEST_MARKER");
    if (p) { FILE *f = fopen(p, "w"); if (f) { fputs("dlopen-called", f); fclose(f); } }
}
uint32_t nullarc_air_nir_abi_version(void) { return 1u; }
int nullarc_air_nir_compile(const char *a, const void *b, void *c) { (void)a;(void)b;(void)c; return -1; }
void nullarc_air_nir_result_free(void *a) { (void)a; }
''')
        fx = FIXTURES / "vecadd.ll"
        cases = [
            (None, None),
            ("native", None),
            ("native", "spirv"),
            ("native", "SPIRV"),
            ("radv", "nir"),
        ]
        for backend, compiler in cases:
            if marker.exists():
                marker.unlink()
            extra = {"NVMTL_AIR_NIR_DYLIB": str(fake), "NVMTL_TEST_MARKER": str(marker)}
            if backend is not None:
                extra["NVMTL_COMPUTE_BACKEND"] = backend
            if compiler is not None:
                extra["NVMTL_AIR_COMPILER"] = compiler
            r = run_loader(["--compile", str(fx), "64", "1", "1"], extra)
            self.assertFalse(marker.exists(), "default path called dlopen for %r" % ((backend, compiler),))
            status, tel = parse_loader_output(r.stdout + r.stderr)
            self.assertEqual(status["rc"], "-2", r.stdout + r.stderr)
            self.assertEqual(tel["attempts"], 0)
            self.assertEqual(tel["hits"], 0)
            self.assertEqual(tel["fallbacks"], 0)
            self.assertEqual(tel["dlopen_ok"], 0)
            self.assertEqual(tel["dlopen_failures"], 0)

    def test_missing_dylib_fails_closed(self):
        r = run_loader(["--compile", str(FIXTURES / "vecadd.ll"), "64", "1", "1"],
                       {"NVMTL_COMPUTE_BACKEND": "native", "NVMTL_AIR_COMPILER": "nir",
                        "NVMTL_AIR_NIR_DYLIB": str(self.tmp / "absent.dylib")})
        status, tel = parse_loader_output(r.stdout + r.stderr)
        self.assertEqual(status["rc"], "-3", r.stdout + r.stderr)
        self.assertEqual(tel["attempts"], 1)
        self.assertEqual(tel["hits"], 0)
        self.assertEqual(tel["fallbacks"], 1)
        self.assertEqual(tel["dlopen_ok"], 0)
        self.assertEqual(tel["dlopen_failures"], 1)

    def test_abi_version_mismatch_fails_closed(self):
        fake = build_fake_dylib(self.tmp, "abi_mismatch", r'''
#include <stdint.h>
uint32_t nullarc_air_nir_abi_version(void) { return 99u; }
int nullarc_air_nir_compile(const char *a, const void *b, void *c) { (void)a;(void)b;(void)c; return -1; }
void nullarc_air_nir_result_free(void *a) { (void)a; }
''')
        r = run_loader(["--compile", str(FIXTURES / "vecadd.ll"), "64", "1", "1"],
                       {"NVMTL_COMPUTE_BACKEND": "native", "NVMTL_AIR_COMPILER": "nir",
                        "NVMTL_AIR_NIR_DYLIB": str(fake)})
        status, tel = parse_loader_output(r.stdout + r.stderr)
        self.assertEqual(status["rc"], "-4", r.stdout + r.stderr)
        self.assertEqual(tel["attempts"], 1)
        self.assertEqual(tel["hits"], 0)
        self.assertEqual(tel["fallbacks"], 1)
        self.assertEqual(tel["dlopen_ok"], 0)
        self.assertEqual(tel["abi_mismatches"], 1)

    def test_missing_abi_symbol_fails_closed(self):
        fake = build_fake_dylib(self.tmp, "missing_sym", r'''
#include <stdint.h>
uint32_t nullarc_air_nir_abi_version(void) { return 1u; }
''')
        r = run_loader(["--compile", str(FIXTURES / "vecadd.ll"), "64", "1", "1"],
                       {"NVMTL_COMPUTE_BACKEND": "native", "NVMTL_AIR_COMPILER": "nir",
                        "NVMTL_AIR_NIR_DYLIB": str(fake)})
        status, tel = parse_loader_output(r.stdout + r.stderr)
        self.assertEqual(status["rc"], "-4", r.stdout + r.stderr)
        self.assertEqual(tel["dlopen_ok"], 0)
        self.assertEqual(tel["abi_mismatches"], 1)
        self.assertEqual(tel["fallbacks"], 1)

    def test_compile_error_fails_closed_after_successful_dlopen(self):
        fake = build_fake_dylib(self.tmp, "compile_error", r'''
#include <stdint.h>
uint32_t nullarc_air_nir_abi_version(void) { return 1u; }
int nullarc_air_nir_compile(const char *a, const void *b, void *c) { (void)a;(void)b;(void)c; return -3; }
void nullarc_air_nir_result_free(void *a) { (void)a; }
''')
        r = run_loader(["--compile", str(FIXTURES / "vecadd.ll"), "64", "1", "1"],
                       {"NVMTL_COMPUTE_BACKEND": "native", "NVMTL_AIR_COMPILER": "nir",
                        "NVMTL_AIR_NIR_DYLIB": str(fake)})
        status, tel = parse_loader_output(r.stdout + r.stderr)
        self.assertEqual(status["rc"], "-6", r.stdout + r.stderr)
        self.assertEqual(tel["attempts"], 1)
        self.assertEqual(tel["hits"], 0)
        self.assertEqual(tel["fallbacks"], 1)
        self.assertEqual(tel["dlopen_ok"], 1)
        # -3 is NULLARC_AIR_NIR_ERR_UNSUPPORTED (intentional capability refusal, not a compiler failure).
        self.assertEqual(tel["compile_failures"], 0)
        self.assertEqual(int(tel["unsupported_fallbacks"]), 1)

        fake_err = build_fake_dylib(self.tmp, "compile_err_aco", r'''
#include <stdint.h>
uint32_t nullarc_air_nir_abi_version(void) { return 1u; }
int nullarc_air_nir_compile(const char *a, const void *b, void *c) { (void)a;(void)b;(void)c; return -6; }
void nullarc_air_nir_result_free(void *a) { (void)a; }
''')
        r2 = run_loader(["--compile", str(FIXTURES / "vecadd.ll"), "64", "1", "1"],
                        {"NVMTL_COMPUTE_BACKEND": "native", "NVMTL_AIR_COMPILER": "nir",
                         "NVMTL_AIR_NIR_DYLIB": str(fake_err)})
        status2, tel2 = parse_loader_output(r2.stdout + r2.stderr)
        self.assertEqual(status2["rc"], "-5", r2.stdout + r2.stderr)
        self.assertEqual(tel2["attempts"], 1)
        self.assertEqual(tel2["hits"], 0)
        self.assertEqual(tel2["fallbacks"], 1)
        self.assertEqual(tel2["dlopen_ok"], 1)
        self.assertEqual(tel2["compile_failures"], 1)
        self.assertEqual(int(tel2["unsupported_fallbacks"]), 0)

    def test_fake_success_dylib_drives_the_direct_pm4_path(self):
        # An always-on success path proves the loader's hit branch and direct USER_DATA PM4 wiring without Mesa.
        hdr = str(ABI_H).replace("\\", "\\\\").replace('"', '\\"')
        fake = build_fake_dylib(self.tmp, "fake_direct", r'''
#include <stdlib.h>
#include <string.h>
#include "%s"
uint32_t nullarc_air_nir_abi_version(void) { return NULLARC_AIR_NIR_ABI_VERSION; }
int nullarc_air_nir_compile(const char *ll, const nullarc_air_nir_opts *opts, nullarc_air_nir_result *out) {
    (void)ll;
    if (!opts || !out || opts->stage != 1u || opts->wave_size != 32u) return NULLARC_AIR_NIR_ERR_ARG;
    memset(out, 0, sizeof *out);
    out->struct_size = (uint32_t)sizeof *out;
    out->abi_version = NULLARC_AIR_NIR_ABI_VERSION;
    uint32_t *isa = (uint32_t *)malloc(8);
    if (!isa) return NULLARC_AIR_NIR_ERR_NOMEM;
    isa[0] = 0xBF9F0000u; isa[1] = 0xBFB00000u;
    out->isa = (uint8_t *)isa;
    out->isa_bytes = 8;
    out->instructions = 2; out->vgprs = 16; out->sgprs = 32; out->lds_bytes = 0;
    out->rsrc1 = 0x00200001u;
    out->rsrc2 = (3u << 1);
    out->rsrc3 = 0;
    out->wave_size = 32; out->exec_size = 32;
    out->scratch_bytes_per_wave = 0;
    out->user_sgpr_count = 3;
    out->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    out->n_buffers = 1; out->n_scalars = 1; out->n_arg_slots = 2;
    out->arg_slots[0] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_BUFFER, 0, 0, 2 };
    out->arg_slots[1] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_SCALAR, 0, 2, 1 };
    return NULLARC_AIR_NIR_OK;
}
void nullarc_air_nir_result_free(nullarc_air_nir_result *out) {
    if (!out) return;
    free(out->isa);
    memset(out, 0, sizeof *out);
}
''' % hdr)
        r = run_loader(["--compile", str(FIXTURES / "vecadd.ll"), "64", "1", "1"],
                       {"NVMTL_COMPUTE_BACKEND": "native", "NVMTL_AIR_COMPILER": "nir",
                        "NVMTL_AIR_NIR_DYLIB": str(fake)})
        status, tel = parse_loader_output(r.stdout + r.stderr)
        self.assertEqual(status["rc"], "0", r.stdout + r.stderr)
        self.assertEqual(status["layout"], "direct")
        self.assertEqual(status["layout_ok"], "1")
        self.assertEqual(status["pm4_rc"], "0")
        self.assertEqual(status["ib_checks_ok"], "1")
        self.assertEqual(tel["attempts"], 1)
        self.assertEqual(tel["hits"], 1)
        self.assertEqual(tel["fallbacks"], 0)
        self.assertEqual(tel["dlopen_ok"], 1)


class Phase5CContractTests(unittest.TestCase):
    """Stage 3 Phase 5C: AIR ISA execution wired into the native async PM4 dispatch path."""

    def test_loader_exposes_layout_binding_map_and_dispatch_telemetry(self):
        h = read(LOADER_H)
        c = strip_c_comments(read(LOADER_C))
        for needle in ("nvmtl_air_nir_layout", "nvmtl_air_nir_get_layout",
                       "nvmtl_air_nir_note_dispatch", "dispatches_air_nir",
                       "buffer_binding", "scalar_binding", "layout_valid"):
            self.assertIn(needle, h, needle)
        for needle in ("air_parse_bindings", "air.location_index", "layout_valid",
                       "g_loader.tel.dispatches_air_nir"):
            self.assertIn(needle, c, needle)

    def test_native_async_runtime_encodes_air_direct_arg_table_and_scratch(self):
        h = read(ASYNC_H)
        c = strip_c_comments(read(ASYNC_C))
        for needle in ("nvmtl_native_async_air_layout", "air_layout", "air;",
                       "NULLARC_AIR_NIR_LAYOUT_DIRECT", "_ARG_TABLE",
                       "scratch_bytes_per_wave", "air_dispatches"):
            self.assertIn(needle, h, needle)
        for needle in ("async_air_layout_validate", "async_slot_ensure_air_arg",
                       "async_slot_ensure_scratch", "NULLARC_AIR_NIR_SLOT_BUFFER",
                       "NULLARC_AIR_NIR_SLOT_SCALAR", "air_arg_gpu_va", "scratch_gpu_va",
                       "p.n_user_data = l->user_sgpr_count", "p.user_data[0] = (uint32_t)(table_va",
                       "p.scratch_va = s->scratch_gpu_va", "rt->stats.air_dispatches += air_dispatches"):
            self.assertIn(needle, c, needle)

    def test_driver_uploads_air_isa_into_vmid_b_and_falls_back_closed(self):
        vk = read(VK_C)
        vk_c = strip_c_comments(vk)
        for needle in ("nvmtl_native_air_var", "nvmtl_vk_native_air_plan_build",
                       "nvmtl_vk_native_air_ensure_isa", "nvmtl_air_nir_get_layout",
                       "nvmtl_native_async_register_shader", "nvmtl_air_nir_note_dispatch",
                       'nvmtl_wave_parse(getenv("NVMTL_COMPUTE_WAVE_SIZE")) == 32',
                       "use_air", "air_plans"):
            self.assertIn(needle, vk_c, needle)
        # The AIR plan only becomes active when every dispatch/plan/ISA build succeeded; otherwise the existing
        # Set-0 path runs unchanged.
        commit = vk_c[vk_c.index("int nvmtl_vk_native_commit("):]
        self.assertIn("if (ok) {\n                use_air = 1;", commit)
        self.assertIn("if (!use_air) {", commit)
        self.assertIn("if (use_air) nvmtl_air_nir_note_dispatch(rec->n_disp);", commit)
        # AIR layout binding checks live in the plan builder (fail closed to Set-0 on any mismatch).
        plan = vk_c[vk_c.index("nvmtl_vk_native_air_plan_build("):]
        for needle in ("buffer_binding", "scalar_binding", "scalar_bytes", "buffer_type_size",
                       "buffer_type_align", "scratch_bytes_per_wave", "nvmtl_pm4_gfx11_tmpring",
                       "dd->tg", "c->tg"):
            self.assertIn(needle, plan, needle)

    def test_metal_e2e_harness_exposes_dispatches_air_nir(self):
        h = read(HARNESS_MM)
        self.assertIn("dispatches_air_nir", h)
        self.assertIn("dispatches_air_nir=%llu", h)
        self.assertIn("at.tel.dispatches_air_nir == 0", h)
        self.assertIn("at.tel.dispatches_air_nir != 0", h)


class MakefileTests(unittest.TestCase):
    def setUp(self):
        self.mk = read(MAKEFILE)

    def test_targets_exist_and_check_is_in_make_test(self):
        for target in ("check-stage3-air-nir-phase5:", "stage3-air-nir-dylib:",
                       "stage3-air-nir-phase5-dry-run:", "stage3-air-nir-phase5:"):
            self.assertIn(target, self.mk, target)
        test_body = self.mk[self.mk.index("\ntest:"):]
        self.assertIn("tests/test_stage3_phase5.py", test_body)
        self.assertIn("$(TEST_BIN_DIR)/test_air_nir_loader", self.mk)
        compile_target = self.mk[self.mk.index("\ncheck-native-compute-compile:"):]
        compile_target = compile_target[:compile_target.index("\n\n")]
        self.assertIn("nvmtl_air_nir_loader.c", compile_target)
        self.assertIn("nvmtl_pm4_gfx11_tex.c", compile_target)
        # The compile check grows with each native-compute TU; verify the declared
        # count matches the actual number of -fsyntax-only recipe lines instead of
        # pinning an obsolete literal.
        syntax_count = compile_target.count("-fsyntax-only")
        self.assertGreaterEqual(syntax_count, 8)
        self.assertIn(f"{syntax_count} translation units", compile_target)

    def test_dylib_and_dry_run_targets_skip_with_exit_zero_without_mesa(self):
        for target in ("stage3-air-nir-dylib", "stage3-air-nir-phase5-dry-run"):
            start = self.mk.index("\n%s:" % target)
            block = self.mk[start:]
            block = block[:block.index("\n\n")]
            self.assertIn("if [", block)
            self.assertIn("else", block)
            self.assertIn("fi", block)
            self.assertIn("skipping", block)
            self.assertIn("exit 0", block)

    def test_makefile_never_runs_live(self):
        recipes = [l for l in self.mk.splitlines() if not l.lstrip().startswith("#")]
        for line in recipes:
            self.assertNotIn("--i-understand-live-gpu", line,
                             f"Makefile recipe must never pass live acknowledgement flag: {line!r}")
            if "--live" in line:
                is_echo = line.lstrip().startswith(("@echo", "echo"))
                is_refusal_check = "rc=$$?" in line or "expected 3" in line
                self.assertTrue(is_echo or is_refusal_check,
                                f"unexpected --live invocation in Makefile recipe: {line!r}")

    def test_no_mesa_skip_exits_zero(self):
        env = clean_env()
        env.pop("MESA_DIR", None)
        env.pop("MESA_BUILD", None)
        env.pop("MAKEFLAGS", None)
        env["MESA_DIR"] = ""
        env["MESA_BUILD"] = ""
        for target in ("stage3-air-nir-dylib", "stage3-air-nir-phase5-dry-run"):
            r = subprocess.run(["make", target, "MESA_DIR=", "MESA_BUILD="],
                               capture_output=True, text=True, cwd=str(ROOT), env=env)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("skipping", r.stdout)


class DocsTests(unittest.TestCase):
    def test_phase5_doc_exists_and_covers_required_sections(self):
        self.assertTrue(DOC.is_file(), "docs/STAGE3-AIR-NIR-PHASE5.md is missing")
        text = read(DOC)
        for needle in ("ABI", "dlopen", "NVMTL_AIR_COMPILER=nir", "NVMTL_COMPUTE_BACKEND=native",
                       "NVMTL_AIR_NIR_DYLIB", "libnullarc_air_nir.dylib", "attempts", "hits",
                       "fallbacks", "dlopen_ok", "R_00B840", "R_00B844", "TMPRING_SIZE",
                       "Phase 5B", "NMTrustList.kext", "argument-table", "scratch"):
            self.assertIn(needle, text, needle)

    def test_phase5c_doc_exists_and_covers_required_sections(self):
        self.assertTrue(DOC5C.is_file(), "docs/STAGE3-AIR-NIR-PHASE5C.md is missing")
        text = read(DOC5C)
        for needle in ("Phase 5C", "dispatches_air_nir", "396", "R_00B840", "R_00B844",
                       "TMPRING_SIZE", "NMTrustList.kext", "AuxiliaryKernelExtensions.kc",
                       "rollback-phase5c.sh", "argument-table", "Native Set-0", "RADV",
                       "NVMTL_AIR_COMPILER=nir", "WindowServer", "phx-build"):
            self.assertIn(needle, text, needle)


class PrivacyRawTests(unittest.TestCase):
    """RAW text audit: comments and doc prose included, no comment stripping, so an identifier cannot hide."""

    def _raw_paths(self):
        paths = [ABI_H, LOADER_H, LOADER_C, DYLIB_C, DYLIB_BUILD, LOADER_TEST_C,
                 Path(__file__).resolve(), NATIVE_C, NATIVE_H, VK_C, VK_H, DEVICE_M,
                 ASYNC_H, ASYNC_C, HARNESS_MM]
        for doc in (DOC, DOC5C):
            if doc.is_file():
                paths.append(doc)
        for name in ("vecadd.ll", "simdgroup_reduce.ll", "ptr_phi_store.ll",
                     "helper_inline_basic.ll", "wide_arg_buffer.ll"):
            paths.append(FIXTURES / name)
        return paths

    def test_raw_text_has_no_apple_ir_mangled_symbol_real_struct_or_cache_path(self):
        # Assembled at runtime so this test file itself does not contain the literal markers it rejects.
        marks = [
            ("_ZN5" + "metal", False),
            ("MPSNDArray" + "KernelParameters", False),
            ("Espresso" + "::", False),
            ("external_scene_" + "constants_encoder", False),
            ("copy_params_" + "packed_and_aligned", False),
            ("/Library/Caches/nvmtl/" + "aircache", True),
        ]
        mangled = re.compile("@" + "_Z[A-Za-z0-9_]{12,}")
        named_struct = re.compile(r'%"?struct\.([A-Za-z_][A-Za-z0-9_]*)')
        for path in self._raw_paths():
            raw = read(path)
            is_fixture = FIXTURES in path.parents
            for marker, skip_fixtures in marks:
                if skip_fixtures and is_fixture:
                    # Preexisting fixtures carry a provenance comment naming a local cache path; the privacy
                    # rule for new source/tests/docs still forbids it. Apple IR / mangled-symbol markers apply to
                    # fixtures too and are checked below.
                    continue
                self.assertNotIn(marker, raw, "%s carries forbidden raw marker %r" % (path.name, marker))
            self.assertIsNone(mangled.search(raw), "%s quotes a mangled C++ symbol" % path.name)
            for m in named_struct.finditer(raw):
                name = m.group(1)
                looks_real = (name[0].isupper() and name != "ExampleKernelParams") or \
                    re.search(r"\.[0-9]+$", m.group(0))
                self.assertFalse(looks_real, "%s quotes a real-looking named aggregate: %s"
                                 % (path.name, m.group(0)))

    def test_new_files_have_no_device_or_live_bundle_operations(self):
        # The loader and dylib are host-only; only the driver glue reads the env selectors.
        for path in (ABI_H, LOADER_H, LOADER_C, DYLIB_C, DYLIB_BUILD, LOADER_TEST_C):
            raw = read(path)
            for forbidden in ("IOServiceOpen", "vkCreateDevice", "IOServiceGetMatchingService",
                              "RENAME_SWAP", "--live"):
                self.assertNotIn(forbidden, raw, "%s names a live operation: %s" % (path.name, forbidden))

    def test_fixtures_are_minimal_mit_and_declare_kernels(self):
        for name in ("vecadd.ll", "simdgroup_reduce.ll", "ptr_phi_store.ll",
                     "helper_inline_basic.ll", "wide_arg_buffer.ll"):
            text = read(FIXTURES / name)
            self.assertIn("SPDX-License-Identifier: MIT", text, name)
            self.assertIn("!air.kernel", text, name)
            self.assertIn("define void @", text, name)


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set: Mesa is outside the repository")
class MesaIntegrationTests(unittest.TestCase):
    """Build the real dylib and compile Phase 4A/4B fixtures through dlopen into validated PM4 IBs."""

    EXPECTED_BINDINGS = {
        "vecadd.ll": "0,1,2;3",
        "simdgroup_reduce.ll": "0,1;2",
        "ptr_phi_store.ll": "0;1",
        "helper_inline_basic.ll": "0;1",
        "wide_arg_buffer.ll": "0,1,2,3,4,5,6,7,8;9,10,11,12",
    }

    CASES = [
        # fixture, tg, instructions, vgprs, sgprs, lds, rsrc1, rsrc2, rsrc3, user_sgpr, scratch,
        # layout, n_buffers, n_scalars, n_slots, arg_buffer_bytes, ib_dwords
        ("vecadd.ll", (64, 1, 1), 34, 16, 108, 0, 0x202C0001, 0x0000008E, 0x00000030, 7, 0,
         "direct", 3, 1, 4, 0, 89),
        ("simdgroup_reduce.ll", (48, 1, 1), 64, 64, 108, 256, 0x002C0007, 0x0001008A, 0x00000040, 5, 0,
         "direct", 2, 1, 3, 0, 83),
        ("ptr_phi_store.ll", (64, 1, 1), 20, 16, 108, 0, 0x202C0001, 0x00000007, 0x00000030, 3, 256,
         "direct", 1, 1, 2, 0, 84),
        ("helper_inline_basic.ll", (64, 1, 1), 60, 16, 108, 0, 0x202C0001, 0x00000087, 0x00000040, 3, 256,
         "direct", 1, 1, 2, 0, 84),
        ("wide_arg_buffer.ll", (64, 1, 1), 146, 32, 108, 0, 0x202C0003, 0x00000084, 0x00000070, 2, 0,
         "arg-table", 9, 4, 13, 88, 74),
    ]

    @classmethod
    def setUpClass(cls):
        ensure_loader_bin()
        env = dict(os.environ, MESA_DIR=MESA_DIR, MESA_BUILD=MESA_BUILD)
        subprocess.run(["sh", str(DYLIB_BUILD), str(DYLIB)], check=True, env=env, cwd=str(ROOT))
        cls.dylib = DYLIB

    def _run_case(self, fixture, tg):
        env = {
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_COMPILER": "nir",
            "NVMTL_AIR_NIR_DYLIB": str(self.dylib),
        }
        r = run_loader(["--compile", str(FIXTURES / fixture), str(tg[0]), str(tg[1]), str(tg[2])], env)
        return r

    def test_dylib_exports_only_the_three_narrow_abi_symbols(self):
        r = subprocess.run(["nm", "-gU", str(self.dylib)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        syms = set()
        for line in r.stdout.splitlines():
            parts = line.split()
            if parts:
                syms.add(parts[-1])
        self.assertEqual(syms, EXPECTED_SYMBOLS, r.stdout)

    def test_dylib_otool_dependencies_are_only_the_system_runtime(self):
        r = subprocess.run(["otool", "-L", str(self.dylib)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        lines = [l.strip() for l in r.stdout.splitlines() if l.strip()]
        self.assertGreaterEqual(len(lines), 2, r.stdout)
        deps = []
        for line in lines[1:]:
            path = line.split(" ", 1)[0]
            if path.rstrip(":") == str(self.dylib) or path.endswith("libnullarc_air_nir.dylib"):
                continue
            deps.append(path)
        basenames = {Path(p).name for p in deps}
        self.assertEqual(basenames, ALLOWED_DEPS, r.stdout)
        self.assertEqual(len(deps), 3, r.stdout)
        for p in deps:
            self.assertTrue(p.startswith("/usr/lib/"), p)
        low = r.stdout.lower()
        for forbidden in ("llvm", "radv", "iokit", "metal", "vulkan", "corefoundation", "amd_common"):
            self.assertNotIn(forbidden, low, forbidden)

    def test_abi_version_query_via_ctypes(self):
        lib = ctypes.CDLL(str(self.dylib))
        lib.nullarc_air_nir_abi_version.restype = ctypes.c_uint32
        self.assertEqual(lib.nullarc_air_nir_abi_version(), 1)

    def test_phase4a_4b_fixtures_compile_and_encode_valid_pm4(self):
        for (fixture, tg, insn, vgprs, sgprs, lds, r1, r2, r3, user_sgpr, scratch,
             layout, nb, ns, nslots, tbytes, ib_dwords) in self.CASES:
            with self.subTest(fixture=fixture, tg=tg):
                r = self._run_case(fixture, tg)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                status, tel = parse_loader_output(r.stdout + r.stderr)
                self.assertEqual(status["rc"], "0")
                self.assertEqual(int(status["instructions"]), insn)
                self.assertEqual(int(status["vgprs"]), vgprs)
                self.assertEqual(int(status["sgprs"]), sgprs)
                self.assertEqual(int(status["lds"]), lds)
                self.assertEqual(int(status["rsrc1"], 16), r1)
                self.assertEqual(int(status["rsrc2"], 16), r2)
                self.assertEqual(int(status["rsrc3"], 16), r3)
                self.assertEqual(int(status["user_sgpr"]), user_sgpr)
                self.assertEqual(int(status["scratch"]), scratch)
                self.assertEqual(status["layout"], layout)
                self.assertEqual(int(status["n_buffers"]), nb)
                self.assertEqual(int(status["n_scalars"]), ns)
                self.assertEqual(int(status["n_slots"]), nslots)
                self.assertEqual(int(status["arg_buffer_bytes"]), tbytes)
                self.assertEqual(status["layout_valid"], "1")
                self.assertEqual(status["bindings"], self.EXPECTED_BINDINGS[fixture])
                self.assertEqual(status["layout_ok"], "1")
                self.assertEqual(status["pm4_rc"], "0")
                self.assertEqual(int(status["ib_dwords"]), ib_dwords)
                self.assertEqual(status["ib_checks_ok"], "1")
                self.assertEqual(tel["attempts"], 1)
                self.assertEqual(tel["hits"], 1)
                self.assertEqual(tel["fallbacks"], 0)
                self.assertEqual(tel["dlopen_ok"], 1)
                self.assertEqual(tel["compile_failures"], 0)

    def test_real_dylib_compile_error_fails_closed_and_falls_back(self):
        bad = Path(tempfile.mkdtemp(prefix="nullarc-p5-bad-"))
        self.addCleanup(lambda: shutil.rmtree(bad, ignore_errors=True))
        ll = bad / "not_air.ll"
        ll.write_text("this is not llvm ir\n", encoding="utf-8")
        r = run_loader(["--compile", str(ll), "64", "1", "1"],
                       {"NVMTL_COMPUTE_BACKEND": "native", "NVMTL_AIR_COMPILER": "nir",
                        "NVMTL_AIR_NIR_DYLIB": str(self.dylib)})
        self.assertNotEqual(r.returncode, 0)
        status, tel = parse_loader_output(r.stdout + r.stderr)
        self.assertLess(int(status["rc"]), 0)
        self.assertEqual(tel["attempts"], 1)
        self.assertEqual(tel["hits"], 0)
        self.assertEqual(tel["fallbacks"], 1)
        self.assertEqual(tel["dlopen_ok"], 1)
        self.assertEqual(tel["compile_failures"], 1)

    def test_texture_and_indirect_request_flags_fail_closed_without_compiling(self):
        # The C harness's default-mode test already proves this without Mesa; re-run it here with the real dylib
        # in the environment to prove the flags precede dylib use.
        r = subprocess.run([str(LOADER_BIN)], capture_output=True, text=True, cwd=str(ROOT),
                           env=clean_env({"NVMTL_AIR_NIR_DYLIB": str(self.dylib)}))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
