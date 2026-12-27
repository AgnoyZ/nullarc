#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 316 offline runner: original-C AIR real f32/vector semantic decode -> text -> frontend.

Always (hermetic, no Mesa): builds tests/test_item316_air_real_decode.c under
ASan/UBSan together with the real decoder and pure-C loader/metadata helpers and
runs hand-authored bitcode fixtures through:

  bytes -> nvmtl_air_decode_semantic_ex(FLOAT_VECTOR) -> nvmtl_air_decode_to_text
        -> metadata consumers / expected semantic assertions.

When MESA_DIR/MESA_BUILD point at an external Mesa build tree: also builds the
real libnullarc_air_nir.dylib with tools/stage3_air_nir_poc/build_dylib.sh into
a private worktree build directory and compiles the decoded VS/PS text through
the actual nvmtl_air_nir_compile_graphics loader path (AIR parser -> NIR
validation -> ACO Wave32), checking graphics ABI fields, bindings and
non-trivial ISA.

Strictly CPU-only; no GPU, IOKit device, live path, LLVM code/tool/import,
Vulkan/RADV dependency, install or system mutation. Run under nice -n 15.
"""
from __future__ import annotations

import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
TEST_C = ROOT / "tests" / "test_item316_air_real_decode.c"
BUILD_DYLIB = ROOT / "tools" / "stage3_air_nir_poc" / "build_dylib.sh"
GEN_TOOL = ROOT / "tools" / "item316_air_real_gen.py"
DOC = ROOT / "docs" / "item316-air-real-decode.md"

C_SOURCES = (
    "src/nmplugin/nvmtl_air_decode.c",
    "src/nmplugin/nvmtl_air_nir_loader.c",
    "src/nmplugin/nvmtl_pm4_compute.c",
    "src/nmplugin/nvmtl_native_compute.c",
    "src/nmplugin/nvmtl_native_render_g2_runtime.c",
    "src/nmplugin/nvmtl_g2_pipeline_shape.c",
    "src/nmplugin/nvmtl_g2_backend_ops.c",
    "src/nmplugin/nvmtl_g2_runtime_adapter.c",
    "src/nmplugin/nvmtl_g2_shape_fb_map.c",
)

# Exact repository-relative production paths: decoder implementation plus the
# one standalone Item 317 gateway consumer. Lookalike names and any other
# production file must fail the unwired audit.
DECODER_SOURCE_PATHS = frozenset({
    "src/nmplugin/nvmtl_air_decode.c",
    "src/nmplugin/nvmtl_air_decode.h",
})
GATEWAY_SOURCE_PATHS = frozenset({
    "src/nmplugin/nvmtl_air_gateway.c",
    "src/nmplugin/nvmtl_air_gateway.h",
})
STRICT_LOADER_SOURCE_PATHS = frozenset({
    "src/nmplugin/nvmtl_air_loader_strict.c",
    "src/nmplugin/nvmtl_air_loader_strict.h",
    "src/nmplugin/nvmtl_air_strict_compile.c",
    "src/nmplugin/nvmtl_air_strict_compile.h",
})
CONSTANTS_SOURCE_PATHS = frozenset({
    "src/nmplugin/nvmtl_air_constants.c",
    "src/nmplugin/nvmtl_air_constants.h",
})

# Item 343 independent CONSTANTS_BLOCK decoder is a read-only consumer of
# decoder type-table/status/error declarations only; it must not call the
# semantic decoder/scan/text runtime entries and stays unwired.
CONSTANTS_ALLOWED_DECODER_INTERFACES = frozenset({
    "NVMTL_AIR_DECODE_ERR_ARG",
    "NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE",
    "NVMTL_AIR_DECODE_ERR_MALFORMED",
    "NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT",
    "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD",
    "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC",
    "NVMTL_AIR_DECODE_OK",
    "NVMTL_AIR_SEM_MAX_ARRAY_ELEMENTS",
    "NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS",
    "NVMTL_AIR_SEM_MAX_TYPES",
    "NVMTL_AIR_SEM_MAX_VEC_LANES",
    "NVMTL_AIR_SEM_NO_INDEX",
    "NVMTL_AIR_SEM_TYPE_ARRAY",
    "NVMTL_AIR_SEM_TYPE_FLOAT",
    "NVMTL_AIR_SEM_TYPE_FUNCTION",
    "NVMTL_AIR_SEM_TYPE_HALF",
    "NVMTL_AIR_SEM_TYPE_INTEGER",
    "NVMTL_AIR_SEM_TYPE_POINTER",
    "NVMTL_AIR_SEM_TYPE_STRUCT",
    "NVMTL_AIR_SEM_TYPE_VECTOR",
    "nvmtl_air_decode",
    "nvmtl_air_decode_error_t",
    "nvmtl_air_decode_status_t",
    "nvmtl_air_sem_type_t",
})
CONSTANTS_FORBIDDEN_DECODER_CALLS = (
    "nvmtl_air_decode_semantic(",
    "nvmtl_air_decode_semantic_ex(",
    "nvmtl_air_decode_to_text(",
    "nvmtl_air_decode_scan(",
    "nvmtl_air_decode_status_str(",
)

# The standalone gateway may use only these existing default 2C decoder
# interfaces. Extended Item 316 opt-ins (semantic_ex / FLOAT_VECTOR types,
# constants and flags) and every other decoder symbol are not allowed.
GATEWAY_ALLOWED_DECODER_INTERFACES = frozenset({
    "NVMTL_AIR_DECODE_CONTRACT_VERSION",
    "NVMTL_AIR_DECODE_MAX_INPUT_BYTES",
    "NVMTL_AIR_DECODE_OK",
    "NVMTL_AIR_DECODE_RAW_MAGIC",
    "NVMTL_AIR_DECODE_WRAPPER_MAGIC",
    "NVMTL_AIR_SEM_CONST_INTEGER",
    "NVMTL_AIR_SEM_LINK_EXTERNAL",
    "NVMTL_AIR_SEM_LINK_INTERNAL",
    "NVMTL_AIR_SEM_MAX_DATALAYOUT",
    "NVMTL_AIR_SEM_MAX_FUNCTIONS",
    "NVMTL_AIR_SEM_MAX_METADATA",
    "NVMTL_AIR_SEM_MAX_NAME",
    "NVMTL_AIR_SEM_MAX_PARAMS",
    "NVMTL_AIR_SEM_MAX_TEXT",
    "NVMTL_AIR_SEM_MAX_TRIPLE",
    "NVMTL_AIR_SEM_MD_NODE",
    "NVMTL_AIR_SEM_MD_STRING",
    "NVMTL_AIR_SEM_MD_VALUE",
    "NVMTL_AIR_SEM_NO_INDEX",
    "NVMTL_AIR_SEM_STAGE_FRAGMENT",
    "NVMTL_AIR_SEM_STAGE_KERNEL",
    "NVMTL_AIR_SEM_TYPE_FUNCTION",
    "NVMTL_AIR_SEM_TYPE_INTEGER",
    "NVMTL_AIR_SEM_TYPE_POINTER",
    "NVMTL_AIR_SEM_TYPE_VOID",
    "NVMTL_AIR_SEM_TYPE_FLOAT",
    "NVMTL_AIR_SEM_TYPE_VECTOR",
    "NVMTL_AIR_SEM_CONST_FLOAT",
    "NVMTL_AIR_SEM_CONST_NULL",
    "NVMTL_AIR_SEM_CONST_VECTOR",
    "NVMTL_AIR_SEM_STAGE_VERTEX",
    "NVMTL_AIR_SEM_MAX_VEC_LANES",
    "NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR",
    "NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO",  # Item 326 guarded VBO VS
    "NVMTL_AIR_SEM_TYPE_STRUCT",            # Item 327 two-field float4 aggregate
    "NVMTL_AIR_SEM_CONST_UNDEF",            # Item 327 struct undef insertvalue operand
    "NVMTL_AIR_SEM_INST_INSERTVALUE",       # Item 327 struct insertvalue
    "NVMTL_AIR_SEM_INST_FLAG_INBOUNDS",
    "NVMTL_AIR_SEM_VALUE_CONSTANT",
    "NVMTL_AIR_SEM_VALUE_FUNCTION",
    "nvmtl_air_decode",
    "nvmtl_air_decode_error_t",
    "nvmtl_air_decode_info_t",
    "nvmtl_air_decode_semantic",
    "nvmtl_air_decode_semantic_ex",
    "nvmtl_air_decode_status_t",
    "nvmtl_air_decode_to_text",
    "nvmtl_air_sem_const_t",
    "nvmtl_air_sem_function_t",
    "nvmtl_air_sem_md_t",
    "nvmtl_air_sem_module_t",
    "nvmtl_air_sem_type_t",
    "nvmtl_air_sem_value_t",
    "nvmtl_air_sem_inst_t",
    "NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT",
    "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC",
    "NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
    "NVMTL_AIR_SEM_ACCESS_NONE",
    "NVMTL_AIR_SEM_ACCESS_READ",
    "NVMTL_AIR_SEM_ACCESS_WRITE",
    "NVMTL_AIR_SEM_ACCESS_READ_WRITE",
    "NVMTL_AIR_SEM_ARG_KIND_BUFFER",
    "NVMTL_AIR_SEM_ARG_KIND_THREAD_POS_GRID",
    "NVMTL_AIR_SEM_CAST_ZEXT",
    "NVMTL_AIR_SEM_CAST_SEXT",
    "NVMTL_AIR_SEM_INST_ADD",
    "NVMTL_AIR_SEM_INST_CAST",
    "NVMTL_AIR_SEM_INST_GEP",
    "NVMTL_AIR_SEM_INST_LOAD",
    "NVMTL_AIR_SEM_INST_STORE",
    "NVMTL_AIR_SEM_MAX_INSTRS",
    "NVMTL_AIR_SEM_VALUE_ARGUMENT",
    "NVMTL_AIR_SEM_VALUE_INSTRUCTION",
})

DECODER_INTERFACE_RE = re.compile(
    r"\b(?:nvmtl_air_decode[A-Za-z0-9_]*|nvmtl_air_sem[A-Za-z0-9_]*|"
    r"NVMTL_AIR_DECODE[A-Za-z0-9_]*|NVMTL_AIR_SEM[A-Za-z0-9_]*)\b"
)


def scan_production_sources(root: pathlib.Path) -> list[str]:
    """Check production sources for direct decoder or indirect gateway wiring.

    Only the exact decoder implementation paths and exact standalone gateway
    paths may mention decoder interfaces. Gateway files are limited to the
    explicit default decoder interface allowlist; every other production file
    must mention neither the decoder nor the gateway.
    """
    failures: list[str] = []
    plugin_dir = root / "src" / "nmplugin"
    if not plugin_dir.is_dir():
        return ["missing src/nmplugin directory"]
    for p in sorted(plugin_dir.iterdir()):
        if not p.is_file() or p.suffix not in (".c", ".h", ".m", ".mm"):
            continue
        rel = p.relative_to(root).as_posix()
        if rel in DECODER_SOURCE_PATHS:
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        if rel in CONSTANTS_SOURCE_PATHS:
            for token in sorted(set(DECODER_INTERFACE_RE.findall(text))):
                if token not in CONSTANTS_ALLOWED_DECODER_INTERFACES:
                    failures.append(
                        f"constants module {rel} references unsupported decoder interface: {token}")
            for call in CONSTANTS_FORBIDDEN_DECODER_CALLS:
                if call in text:
                    failures.append(
                        f"constants module {rel} must not call decoder runtime interface: {call}")
            continue
        if "nvmtl_air_constants" in text:
            failures.append(
                f"constants module must stay unwired; production file references it: {p.name}")
        if rel in GATEWAY_SOURCE_PATHS:
            for token in sorted(set(DECODER_INTERFACE_RE.findall(text))):
                if token not in GATEWAY_ALLOWED_DECODER_INTERFACES:
                    failures.append(
                        f"gateway file {rel} references unsupported decoder interface: {token}"
                    )
            continue
        if rel in STRICT_LOADER_SOURCE_PATHS:
            if "nvmtl_air_decode" in text:
                failures.append(f"strict loader must not call decoder directly: {p.name}")
            continue
        if "nvmtl_air_decode" in text:
            failures.append(f"decoder must stay unwired; production file references it: {p.name}")
        if "nvmtl_air_gateway" in text or "nullarc_air_gateway" in text:
            failures.append(f"gateway must stay unwired; production file references it: {p.name}")
        if "nvmtl_air_loader_strict" in text or "nvmtl_air_strict_" in text:
            if rel not in ("src/nmplugin/NVMTLLibraryLoad.m", "src/nmplugin/NVMTLGL.m"):
                failures.append(
                    f"strict loader must stay scoped to NVMTLLibraryLoad.m; production file references it: {p.name}"
                )
    return failures


def _scan_source_fixture(files: dict[str, str]) -> list[str]:
    with tempfile.TemporaryDirectory(prefix="item316-audit-fixture-") as td:
        root = pathlib.Path(td)
        plugin = root / "src" / "nmplugin"
        plugin.mkdir(parents=True)
        for rel, content in files.items():
            path = root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content, encoding="utf-8")
        return scan_production_sources(root)


def audit_consumer_allowlist_fixtures(failures: list[str]) -> None:
    """Negative (and positive) regression fixtures for the narrow allowlist."""
    valid_gateway_c = (
        '#include "nvmtl_air_decode.h"\n'
        "int gw_probe(nvmtl_air_decode_info_t *i, nvmtl_air_sem_module_t *m,\n"
        "             nvmtl_air_decode_error_t *e)\n"
        "{ return nvmtl_air_decode_semantic(0, 0, i, m, e) == NVMTL_AIR_DECODE_OK ?\n"
        "         NVMTL_AIR_DECODE_CONTRACT_VERSION : 0; }\n"
        "int gw_text(const nvmtl_air_sem_module_t *m, char *o, size_t c, size_t *n,\n"
        "            nvmtl_air_decode_error_t *e)\n"
        "{ return nvmtl_air_decode_to_text(m, o, c, n, e); }\n"
    )
    valid_gateway_h = (
        "/* nvmtl_air_decode_to_text() wrapper; nvmtl_air_decode_status_t */\n"
        "typedef struct { int32_t decode_status; } gw_diag;\n"
    )
    fixtures = (
        (
            "exact gateway default interfaces only",
            {
                "src/nmplugin/nvmtl_air_gateway.c": valid_gateway_c,
                "src/nmplugin/nvmtl_air_gateway.h": valid_gateway_h,
            },
            (),
        ),
        (
            "unexpected decoder caller in production",
            {"src/nmplugin/NVMTLLibraryLoad.m":
                '#include "nvmtl_air_decode.h"\n'
                "int f(void) { return nvmtl_air_decode_semantic(0, 0, 0, 0, 0); }\n"},
            ("decoder must stay unwired; production file references it: NVMTLLibraryLoad.m",),
        ),
        (
            "lookalike gateway filename references gateway",
            {"src/nmplugin/nvmtl_air_gateway_extra.c":
                '#include "nvmtl_air_gateway.h"\n'
                "int f(void) { return nullarc_air_gateway_abi_version(); }\n"},
            ("gateway must stay unwired; production file references it: nvmtl_air_gateway_extra.c",),
        ),
        (
            "lookalike gateway filename references decoder",
            {"src/nmplugin/nvmtl_air_gateway_copy.c": valid_gateway_c},
            ("decoder must stay unwired; production file references it: nvmtl_air_gateway_copy.c",),
        ),
        (
            "lookalike decoder filename references decoder",
            {"src/nmplugin/nvmtl_air_decode_extra.h": valid_gateway_h},
            ("decoder must stay unwired; production file references it: nvmtl_air_decode_extra.h",),
        ),
        (
            "production gateway activation",
            {"src/nmplugin/NVMTLLibraryLoad.m":
                "int f(void) { return nullarc_air_gateway_bytes_to_text(0, 0, 1, \"x\", 0, 0, 0, 0); }\n"},
            ("gateway must stay unwired; production file references it: NVMTLLibraryLoad.m",),
        ),
        (
            "gateway extended semantic interfaces allowed",
            {"src/nmplugin/nvmtl_air_gateway.c":
                valid_gateway_c +
                "int ext(void) { return nvmtl_air_decode_semantic_ex(0, 0, "
                "NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, 0, 0, 0); }\n"},
            (),
        ),
        (
            "gateway extended type in header allowed",
            {"src/nmplugin/nvmtl_air_gateway.h":
                valid_gateway_h +
                "#define GW_TYPE NVMTL_AIR_SEM_TYPE_FLOAT\n"},
            (),
        ),
        (
            "scoped strict loader uses gateway only",
            {"src/nmplugin/nvmtl_air_loader_strict.c":
                '#include "nvmtl_air_gateway.h"\n'
                "int f(void) { return nullarc_air_gateway_bytes_to_text_auto(0,0,0,0,0,0,0,0); }\n",
             "src/nmplugin/nvmtl_air_loader_strict.h":
                "/* strict loader; no decoder calls */\n"},
            (),
        ),
        (
            "strict loader direct decoder call forbidden",
            {"src/nmplugin/nvmtl_air_loader_strict.c":
                '#include "nvmtl_air_decode.h"\n'
                "int f(void) { return nvmtl_air_decode_semantic(0, 0, 0, 0, 0); }\n"},
            ("strict loader must not call decoder directly: nvmtl_air_loader_strict.c",),
        ),
        (
            "lookalike strict loader filename references gateway",
            {"src/nmplugin/nvmtl_air_loader_strict_extra.c":
                '#include "nvmtl_air_gateway.h"\n'
                "int f(void) { return nullarc_air_gateway_abi_version(); }\n"},
            ("gateway must stay unwired; production file references it: nvmtl_air_loader_strict_extra.c",),
        ),
        (
            "unexpected strict loader consumer in production",
            {"src/nmplugin/NVMTLDevice.m":
                '#include "nvmtl_air_loader_strict.h"\n'
                "int f(void) { return nvmtl_air_strict_gate_selected(\"1\"); }\n"},
            ("strict loader must stay scoped to NVMTLLibraryLoad.m; production file references it: NVMTLDevice.m",),
        ),
        (
            "gateway unneeded default decoder interface",
            {"src/nmplugin/nvmtl_air_gateway.c":
                valid_gateway_c +
                "int scan(void) { return nvmtl_air_decode_scan(0, 0, 0, 0); }\n"},
            ("gateway file src/nmplugin/nvmtl_air_gateway.c references unsupported decoder interface: "
             "nvmtl_air_decode_scan",),
        ),
    )
    for label, files, expected in fixtures:
        found = _scan_source_fixture(files)
        if not expected:
            if found:
                failures.append(f"audit fixture {label!r} unexpectedly failed: {found}")
            continue
        for needle in expected:
            if not any(needle in msg for msg in found):
                failures.append(
                    f"audit fixture {label!r} missing expected failure {needle!r}; got {found!r}"
                )


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def run(cmd, *, env=None, timeout=900):
    return subprocess.run(
        [str(c) for c in cmd],
        cwd=str(ROOT),
        env=env,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        timeout=timeout,
    )


def audit(failures: list[str]) -> None:
    dec_h = read("src/nmplugin/nvmtl_air_decode.h")
    dec_c = read("src/nmplugin/nvmtl_air_decode.c")
    test_c = read("tests/test_item316_air_real_decode.c")
    makefile = read("Makefile")
    ci = read("tools/nullarc_offline_ci.py")
    library_load = read("src/nmplugin/NVMTLLibraryLoad.m")
    cache_ver = read("src/nmplugin/nvmtl_cache_version.h")
    cache_rec = read("src/nmplugin/nvmtl_cache_rec.h")

    for tok in (
        "NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR",
        "nvmtl_air_decode_semantic_ex(const uint8_t *air, size_t air_size,",
        "NVMTL_AIR_SEM_TYPE_FLOAT",
        "NVMTL_AIR_SEM_TYPE_VECTOR",
        "NVMTL_AIR_SEM_MAX_VEC_LANES",
        "NVMTL_AIR_SEM_CONST_FLOAT",
        "NVMTL_AIR_SEM_CONST_VECTOR",
        "Supported AIR semantic records: none yet",
    ):
        if tok not in dec_h:
            failures.append(f"decoder header missing token: {tok!r}")
    for tok in (
        "NV_TYPE_CODE_FLOAT",
        "NV_TYPE_CODE_VECTOR",
        "NV_CST_CODE_FLOAT",
        "NV_CST_CODE_AGGREGATE",
        "NV_CST_CODE_DATA",
        "nv_tb_float_scalar",
        "NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR",
        "nvmtl_air_decode_semantic_ex",
    ):
        if tok not in dec_c:
            failures.append(f"decoder source missing token: {tok!r}")
    for bad, pat in (
        ("dlopen call", r"\bdlopen\s*\("),
        ("dlsym call", r"\bdlsym\s*\("),
        ("posix_spawn call", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
        ("popen/system call", r"\b(?:popen|system)\s*\("),
        ("getenv call", r"\bgetenv\s*\("),
        ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
        ("vk call", r"\bvk[A-Z][A-Za-z0-9_]*\s*\("),
    ):
        if re.search(pat, dec_c):
            failures.append(f"decoder must not contain {bad}")
    for needle in ("libLLVM", "air-opt", "libvulkan", "libnvmtl_translate", "nvmtl_cache_"):
        if needle in dec_c:
            failures.append(f"decoder must not reference {needle!r}")

    # No production wiring: decoder stays unwired except the exact standalone
    # gateway consumer paths restricted to the default decoder interface set;
    # production direct decoder or indirect gateway wiring stays forbidden.
    failures.extend(scan_production_sources(ROOT))
    audit_consumer_allowlist_fixtures(failures)
    for anchor in ("air-runtime/libLLVM.dylib", "LLVMParseBitcodeInContext2", "NVMTL_AIR_OPT"):
        if anchor not in library_load:
            failures.append(f"legacy cold-decode anchor missing: {anchor!r}")
    if '#define NVMTL_CACHE_CONTRACT_VERSION "a1"' not in cache_ver:
        failures.append("NVMTL_CACHE_CONTRACT_VERSION must remain a1")
    if "NVMTL_CACHE_KIND_AIR_TEXT = 3" not in cache_rec:
        failures.append("NVMTL_CACHE_KIND_AIR_TEXT must remain 3")

    for tok in (
        "item316_ps_const", "item316_vs_pos", "item316_ps_buf", "item316_ps_zero",
        "item316_ps_data", "item316_int_data", "item316_vs_abs_a", "item316_vs_abs_b",
        "NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR",
        "CHECK_EQ(mod.constants[5].elem_bits[0], 0x3DCCCCCDull)",
        "ret <4 x float> <float 0x3DCCCCCD, float 0x3F000000",
        "make_vertex_abs", "kGoldenVsAbsA", "kGoldenVsAbsB", "CST_CODE_DATA",
        "aggregate abs id oob", "aggregate abs arg lane",
        "data f32 operand wider than 32 bits", "data i32 wrong lane count",
        "compile_graphics", "check_gfx_isa", "compare_gfx_results", "check_golden_result",
        "0xBFB00000u", "nvmtl_air_nir_parse_graphics_bindings",
        "punctuated function name",
    ):
        if tok not in test_c:
            failures.append(f"test harness missing token: {tok!r}")

    for tok in ("test-item316-air-real-decode", "tests/test_item316_air_real_decode.py"):
        if tok not in makefile:
            failures.append(f"Makefile missing Item 316 wiring token: {tok!r}")
    if "item316-air-real-decode" not in ci:
        failures.append("offline CI catalog missing item316-air-real-decode")
    if not GEN_TOOL.is_file():
        failures.append("missing reproducible AIR generator tool")
    else:
        gen = GEN_TOOL.read_text(encoding="utf-8")
        for tok in ("xcrun", "metal", "fragment float4", "vertex float4", "kernel void"):
            if tok not in gen:
                failures.append(f"generator missing token: {tok!r}")
    if not DOC.is_file():
        failures.append("missing docs/item316-air-real-decode.md")
    else:
        doc = DOC.read_text(encoding="utf-8")
        for tok in ("xcrun", "metal", "blocker", "hand-authored", "MESA_DIR", "unwired", "a1",
                    "absolute", "CST_CODE_DATA"):
            if tok.lower() not in doc.lower():
                failures.append(f"doc missing token: {tok!r}")

    # Public-repository privacy: no absolute user paths in the new files.
    for rel in (
        "src/nmplugin/nvmtl_air_decode.h", "src/nmplugin/nvmtl_air_decode.c",
        "tests/test_item316_air_real_decode.c", "tests/test_item316_air_real_decode.py",
        "tools/item316_air_real_gen.py", "docs/item316-air-real-decode.md",
    ):
        private_prefixes = ("/" + "Users" + "/", "/" + "Volumes" + "/")
        if any(pref in read(rel) for pref in private_prefixes):
            failures.append(f"private absolute path in {rel}")


def main() -> int:
    failures: list[str] = []
    audit(failures)
    if failures:
        for msg in failures:
            print(f"FAIL: {msg}", file=sys.stderr)
        print(f"test_item316_air_real_decode: {len(failures)} audit violation(s)", file=sys.stderr)
        return 1

    build_root = ROOT / "build"
    build_root.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item316-air-real-decode-", dir=str(build_root)))
    try:
        binary = tmp / "test_item316_air_real_decode"
        cc = os.environ.get("CC", "cc")
        proc = run([
            cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-ffunction-sections", "-fdata-sections", "-Isrc/nmplugin",
            str(TEST_C), *C_SOURCES, "-Wl,-dead_strip", "-o", str(binary),
        ])
        if proc.returncode != 0:
            sys.stderr.write(proc.stdout)
            print("test_item316_air_real_decode: FAIL: C harness build failed", file=sys.stderr)
            return 1

        # Static symbol audit of the compiled production decoder object.
        obj = tmp / "nvmtl_air_decode.o"
        proc = run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                    "-Isrc/nmplugin", "-c", "src/nmplugin/nvmtl_air_decode.c", "-o", str(obj)])
        if proc.returncode != 0:
            sys.stderr.write(proc.stdout)
            print("test_item316_air_real_decode: FAIL: decoder object build failed", file=sys.stderr)
            return 1
        nm = shutil.which("nm") or "/usr/bin/nm"
        proc = run([nm, "-g", str(obj)])
        if proc.returncode != 0:
            print("test_item316_air_real_decode: FAIL: nm audit failed", file=sys.stderr)
            return 1
        if "_nvmtl_air_decode_semantic_ex" not in proc.stdout:
            print("test_item316_air_real_decode: FAIL: missing semantic_ex symbol", file=sys.stderr)
            return 1
        for sym in re.findall(r"(?m)^[0-9A-Fa-f]+\s+[TDSB]\s+(\S+)\s*$", proc.stdout):
            if not sym.startswith("_nvmtl_air_decode_"):
                print(f"test_item316_air_real_decode: FAIL: unexpected global symbol {sym}",
                      file=sys.stderr)
                return 1

        env = dict(os.environ)
        env["ASAN_OPTIONS"] = "detect_leaks=0"

        mesa_dir = os.environ.get("MESA_DIR", "").strip()
        mesa_build = os.environ.get("MESA_BUILD", "").strip()
        if mesa_dir and not mesa_build:
            mesa_build = str(pathlib.Path(mesa_dir) / "build")

        if not mesa_dir:
            proc = run([str(binary)], env=env)
            if proc.returncode != 0:
                sys.stderr.write(proc.stdout)
                print("test_item316_air_real_decode: FAIL (decode/text run)", file=sys.stderr)
                return 1
            print(proc.stdout.strip())
            print("test_item316_air_real_decode: OK (decode/text/metadata checks; real AIR frontend "
                  "compile skipped: set MESA_DIR and MESA_BUILD to an external Mesa build tree to "
                  "enable it; Metal compiler unavailable so fixtures are hand-authored bitcode)")
            return 0

        dylib = tmp / "libnullarc_air_nir.dylib"
        genv = dict(env)
        genv["MESA_DIR"] = mesa_dir
        genv["MESA_BUILD"] = mesa_build
        genv["TMPDIR"] = str(tmp)
        proc = run(["sh", str(BUILD_DYLIB), str(dylib)], env=genv)
        if proc.returncode != 0 or not dylib.is_file():
            sys.stderr.write(proc.stdout)
            print("test_item316_air_real_decode: FAIL: could not build libnullarc_air_nir.dylib "
                  "from the external Mesa tree", file=sys.stderr)
            return 1
        proc = run([str(binary), str(dylib)], env=env)
        if proc.returncode != 0 or "SKIP frontend" in proc.stdout:
            sys.stderr.write(proc.stdout)
            print("test_item316_air_real_decode: FAIL: real AIR frontend/loader checks", file=sys.stderr)
            return 1
        print(proc.stdout.strip())
        print("test_item316_air_real_decode: OK (decode/text/metadata + actual AIR frontend through "
              "libnullarc_air_nir.dylib: VS/PS constant float4 ISA/ABI/bindings, hand-authored bitcode; "
              "strictly CPU-only)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
