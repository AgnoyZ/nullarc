#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 318 production strict LLVM-free AIR loader + gateway v2 runner.

Strictly CPU-only and hermetic:
  * audits the production wiring in NVMTLLibraryLoad.m (gateway/strict loader
    called before legacy AIR cache, LLVM load, air-opt or translation), the
    gateway v2 ABI/cache namespace, the scoped loader-only consumer edge,
    plugin build wiring, frozen legacy a1/.cll cache, default compatibility
    and unchanged standalone device gates;
  * builds the minimal strict-only production binary (strict loader + gateway
    + decoder, no frontend/translator/LLVM) and audits its object undefined
    symbols and otool dependencies, then runs the production entry offline
    with forbidden-call counters on cold, warm, corrupt, missing-cache and
    unsupported inputs;
  * builds and runs tests/test_item318_air_strict_loader.c with ASan/UBSan and
    the real production objects under renamed decoder counters;
  * optionally builds the real libnullarc_air_nir.dylib from MESA_DIR/
    MESA_BUILD and compiles cold/warm gateway text for compute/VS/PS against
    independently written golden text/ISA/ABI evidence.

Run with `nice -n 15 python3 -B tests/test_item318_air_strict_loader.py`.
"""
from __future__ import annotations

import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
TEST_C = ROOT / "tests" / "test_item318_air_strict_loader.c"
FORBIDDEN_H = ROOT / "tests" / "test_item318_forbidden_calls.h"
GATEWAY_C = ROOT / "src/nmplugin/nvmtl_air_gateway.c"
GATEWAY_H = ROOT / "src/nmplugin/nvmtl_air_gateway.h"
STRICT_C = ROOT / "src/nmplugin/nvmtl_air_loader_strict.c"
STRICT_H = ROOT / "src/nmplugin/nvmtl_air_loader_strict.h"
STRICT_COMPILE_C = ROOT / "src/nmplugin/nvmtl_air_strict_compile.c"
STRICT_COMPILE_H = ROOT / "src/nmplugin/nvmtl_air_strict_compile.h"
NATIVE_LOADER_C = ROOT / "src/nmplugin/nvmtl_air_nir_loader.c"
DECODER_C = ROOT / "src/nmplugin/nvmtl_air_decode.c"
BUILD_DYLIB = ROOT / "tools/stage3_air_nir_poc/build_dylib.sh"

FRONTEND_SOURCES = (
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

FORBIDDEN_IMPORT_RE = re.compile(
    r"^(?:_?)(?:dlopen|dlsym|posix_spawn[A-Za-z0-9_]*|popen|system|execve|execl|execv|fork|"
    r"vfork|LLVM[A-Za-z0-9_]*|vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*|"
    r"xlate_[A-Za-z0-9_]*|nvmtl_xlate_ready|nvmtl_translate[A-Za-z0-9_]*)$"
)
FORBIDDEN_DEP_SUBSTRINGS = (
    "libLLVM", "air-opt", "libvulkan", "vulkan", "libnvmtl_translate", "translate",
    "radeon", "Radeon", "turnip", "Turnip", "Metal", "IOKit",
)
ALLOWED_GATEWAY_DECODER_IMPORTS = {
    "_nvmtl_air_decode_semantic",
    "_nvmtl_air_decode_semantic_ex",
    "_nvmtl_air_decode_to_text",
}
CONSTANTS_READONLY_INTERFACES = frozenset({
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
    "nvmtl_air_decode_error_t",
    "nvmtl_air_sem_type_t",
})
CONSTANTS_FORBIDDEN_TOKENS = (
    "nvmtl_air_gateway", "nullarc_air_gateway", "NVMTL_AIR_GATEWAY",
    "nvmtl_air_loader_strict", "nvmtl_air_strict_",
)
CONSTANTS_FORBIDDEN_NEEDLES = (
    "libLLVM", "air-opt", "libvulkan", "libnvmtl_translate",
    "metal2vulkan", "nvmtl_cache_",
)
AIR_METADATA_SOURCE_PATHS = frozenset({
    "src/nmplugin/air_metadata.c",
    "src/nmplugin/air_metadata.h",
})
AIR_METADATA_READONLY_INTERFACES = frozenset({
    "NVMTL_AIR_DECODE_ERR_ARG",
    "NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE",
    "NVMTL_AIR_DECODE_ERR_MALFORMED",
    "NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT",
    "NVMTL_AIR_DECODE_ERR_TRUNCATED",
    "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK",
    "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD",
    "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC",
    "NVMTL_AIR_DECODE_OK",
    "NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID",
    "NVMTL_AIR_SEM_MAX_MD_OPERANDS",
    "NVMTL_AIR_SEM_MAX_STRING",
    "NVMTL_AIR_SEM_MD_NODE",
    "NVMTL_AIR_SEM_MD_STRING",
    "NVMTL_AIR_SEM_MD_VALUE",
    "NVMTL_AIR_SEM_STAGE_FRAGMENT",
    "NVMTL_AIR_SEM_STAGE_KERNEL",
    "NVMTL_AIR_SEM_STAGE_NONE",
    "NVMTL_AIR_SEM_STAGE_VERTEX",
    "nvmtl_air_decode_error_t",
    "nvmtl_air_sem_md_t",
})
AIR_METADATA_FORBIDDEN_TOKENS = (
    "nvmtl_air_gateway", "nullarc_air_gateway", "NVMTL_AIR_GATEWAY",
    "nvmtl_air_loader_strict", "nvmtl_air_strict_",
    "nvmtl_air_constants",
)
AIR_METADATA_FORBIDDEN_NEEDLES = (
    "libLLVM", "air-opt", "libvulkan", "libnvmtl_translate",
    "metal2vulkan", "nvmtl_cache_",
)


FUNCTION_BODY_SOURCE_PATHS = frozenset({
    "src/nmplugin/nvmtl_air_function_body.c",
    "src/nmplugin/nvmtl_air_function_body.h",
})
FUNCTION_BODY_READONLY_INTERFACES = frozenset({
    "NVMTL_AIR_SEM_TYPE_FLOAT",
    "NVMTL_AIR_SEM_TYPE_FUNCTION",
    "NVMTL_AIR_SEM_TYPE_INTEGER",
    "NVMTL_AIR_SEM_TYPE_POINTER",
    "NVMTL_AIR_SEM_TYPE_VECTOR",
    "NVMTL_AIR_SEM_TYPE_VOID",
    "NVMTL_AIR_SEM_VALUE_ARGUMENT",
    "NVMTL_AIR_SEM_VALUE_CONSTANT",
    "NVMTL_AIR_SEM_VALUE_FUNCTION",
    "NVMTL_AIR_SEM_VALUE_INSTRUCTION",
    "NVMTL_AIR_SEM_VALUE_NONE",
    "nvmtl_air_sem_function_t",
    "nvmtl_air_sem_module_t",
    "nvmtl_air_sem_type_t",
    "nvmtl_air_sem_value_t",
})
FUNCTION_BODY_FORBIDDEN_TOKENS = (
    "nvmtl_air_gateway", "nullarc_air_gateway", "NVMTL_AIR_GATEWAY",
    "nvmtl_air_loader_strict", "nvmtl_air_strict_",
    "nvmtl_air_constants", "air_metadata",
)
FUNCTION_BODY_FORBIDDEN_NEEDLES = AIR_METADATA_FORBIDDEN_NEEDLES


def function_body_reference(text: str) -> bool:
    return ("nvmtl_air_function_body" in text or "nvmtl_afb_" in text)


def air_metadata_reference(text: str) -> bool:
    return ("nvmtl_air_metadata" in text or "air_metadata.h" in text or
            "air_metadata.c" in text)
DECODER_INTERFACE_RE = re.compile(
    r"\b(?:nvmtl_air_decode[A-Za-z0-9_]*|nvmtl_air_sem[A-Za-z0-9_]*|"
    r"NVMTL_AIR_DECODE[A-Za-z0-9_]*|NVMTL_AIR_SEM[A-Za-z0-9_]*)\b"
)
FILE_IO_CALL_RE = re.compile(
    r"\b(?:fopen|fopen64|freopen|fdopen|fread|fwrite|fgetc|fputc|fgets|fputs|"
    r"fprintf|fscanf|fclose|fflush|fseek|ftell|rewind|open|openat|creat|read|"
    r"write|pread|pwrite|preadv|pwritev|lseek|lseek64|stat|lstat|fstat|access|"
    r"unlink|unlinkat|remove|rename|renameat|mkdir|rmdir|opendir|readdir|"
    r"closedir|mmap|munmap|msync|dup|dup2|fcntl|ioctl|truncate|ftruncate|"
    r"chmod|chown|link|symlink|readlink|tmpfile|mkstemp|mkdtemp|scandir|glob|"
    r"syscall)\s*\("
)
FILE_IO_INCLUDE_RE = re.compile(
    r'#\s*include\s*[<"](?:stdio|fcntl|unistd|sys/stat|sys/mman|sys/file|'
    r'sys/ioctl|dirent|aio)\.h[>"]'
)
CONSTANTS_FORBIDDEN_SOURCE_PATTERNS = (
    ("dlopen call", r"\bdlopen\s*\("),
    ("dlsym call", r"\bdlsym\s*\("),
    ("posix_spawn call", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
    ("popen/system call", r"\b(?:popen|system)\s*\("),
    ("getenv call", r"\b(?:getenv|setenv|unsetenv)\s*\("),
    ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
    ("vk call", r"\bvk[A-Z][A-Za-z0-9_]*\s*\("),
    ("LLVM include", r'#\s*include\s*[<"]llvm'),
    ("Vulkan include", r'#\s*include\s*[<"]vulkan'),
    ("IOKit include", r'#\s*include\s*[<"]IOKit'),
    ("dlfcn include", r'#\s*include\s*<dlfcn\.h>'),
    ("spawn include", r'#\s*include\s*<spawn\.h>'),
)
ALLOWED_MEMORY_UNDEFINED = frozenset({
    "_memcpy", "_memmove", "_memset", "_bzero", "___bzero",
    "___memset_chk", "___memcpy_chk", "___memmove_chk",
})


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def run(cmd, *, env=None, cwd=ROOT, timeout=1200):
    return subprocess.run(
        [str(c) for c in cmd],
        cwd=str(cwd),
        env=env,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        timeout=timeout,
    )


def fail(msg: str) -> None:
    print(f"test_item318_air_strict_loader: FAIL: {msg}", file=sys.stderr)


def _strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    return text


def parse_public_decoder_header(header_text: str) -> dict:
    code = _strip_c_comments(header_text)
    macros = set()
    for m in re.finditer(r"(?m)^[ \t]*#[ \t]*define[ \t]+([A-Za-z_][A-Za-z0-9_]*)", code):
        macros.add(m.group(1))
    typedefs = set()
    for m in re.finditer(r"typedef\s+(?:struct|enum|union)\b[^;{]*\{.*?\}\s*([A-Za-z_][A-Za-z0-9_]*)\s*;", code, re.S):
        typedefs.add(m.group(1))
    for m in re.finditer(r"typedef\s+(?!struct\b|enum\b|union\b)([^;]+?)\s+([A-Za-z_][A-Za-z0-9_]*)\s*;", code):
        typedefs.add(m.group(2))
    enum_constants = set()
    for m in re.finditer(r"(?:typedef\s+)?enum\s*(?:[A-Za-z_][A-Za-z0-9_]*)?\s*\{(.*?)\}\s*[A-Za-z_][A-Za-z0-9_]*\s*;", code, re.S):
        for item in m.group(1).split(","):
            em = re.match(r"\s*([A-Za-z_][A-Za-z0-9_]*)", item)
            if em:
                enum_constants.add(em.group(1))
    functions = set()
    for m in re.finditer(r"\b(nvmtl_air_decode_[A-Za-z0-9_]*)\s*\([^;{}]*\)\s*;", code):
        functions.add(m.group(1))
    return {"macros": macros, "enum_constants": enum_constants,
            "typedefs": typedefs, "functions": functions}


def constants_module_source_failures(dec_header_text: str, constants_c: str,
                                     constants_h: str) -> list[str]:
    failures: list[str] = []
    info = parse_public_decoder_header(dec_header_text)
    declared = (info["macros"] | info["enum_constants"] |
                info["typedefs"] | info["functions"])
    for name, text in (("nvmtl_air_constants.c", constants_c),
                       ("nvmtl_air_constants.h", constants_h)):
        code = _strip_c_comments(text)
        scan = re.sub(r'#\s*include\s*[<"]nvmtl_air_decode\.h[>"]', " ", code)
        for token in sorted(set(DECODER_INTERFACE_RE.findall(scan))):
            if token not in CONSTANTS_READONLY_INTERFACES:
                if token in declared:
                    failures.append(
                        f"constants module {name} must not reference {token}: {name}")
                else:
                    failures.append(
                        f"constants module {name} references undeclared decoder interface: {token}")
            elif token not in declared:
                failures.append(
                    f"constants module {name} references undeclared decoder interface: {token}")
        for m in FILE_IO_CALL_RE.finditer(code):
            fn = m.group(0).split("(", 1)[0].strip()
            failures.append(
                f"constants module {name} contains forbidden file I/O call: {fn}")
        for m in FILE_IO_INCLUDE_RE.finditer(code):
            failures.append(
                f"constants module {name} contains forbidden file I/O include: {m.group(0)}")
        if re.search(r"\b(?:FILE|DIR|struct\s+stat)\b", code):
            failures.append(f"constants module {name} references file I/O type")
        for bad in CONSTANTS_FORBIDDEN_TOKENS:
            if bad in code:
                failures.append(
                    f"constants module {name} must not reference {bad}: {name}")
        for label, pat in CONSTANTS_FORBIDDEN_SOURCE_PATTERNS:
            if re.search(pat, code):
                failures.append(f"constants module {name} contains forbidden {label}")
        for needle in CONSTANTS_FORBIDDEN_NEEDLES:
            if needle in text:
                failures.append(
                    f"constants module {name} contains forbidden string {needle!r}")
    return failures


def air_metadata_module_source_failures(dec_header_text: str, air_c: str,
                                        air_h: str) -> list[str]:
    failures: list[str] = []
    info = parse_public_decoder_header(dec_header_text)
    declared = (info["macros"] | info["enum_constants"] |
                info["typedefs"] | info["functions"])
    for name, text in (("air_metadata.c", air_c), ("air_metadata.h", air_h)):
        code = _strip_c_comments(text)
        scan = re.sub(r'#\s*include\s*[<"]nvmtl_air_decode\.h[>"]', " ", code)
        for token in sorted(set(DECODER_INTERFACE_RE.findall(scan))):
            if token not in AIR_METADATA_READONLY_INTERFACES:
                if token in declared:
                    failures.append(
                        f"air_metadata module {name} must not reference {token}: {name}")
                else:
                    failures.append(
                        f"air_metadata module {name} references undeclared decoder interface: {token}")
            elif token not in declared:
                failures.append(
                    f"air_metadata module {name} references undeclared decoder interface: {token}")
        for m in FILE_IO_CALL_RE.finditer(code):
            fn = m.group(0).split("(", 1)[0].strip()
            failures.append(
                f"air_metadata module {name} contains forbidden file I/O call: {fn}")
        for m in FILE_IO_INCLUDE_RE.finditer(code):
            failures.append(
                f"air_metadata module {name} contains forbidden file I/O include: {m.group(0)}")
        if re.search(r"\b(?:FILE|DIR|struct\s+stat)\b", code):
            failures.append(f"air_metadata module {name} references file I/O type")
        for bad in AIR_METADATA_FORBIDDEN_TOKENS:
            if bad in code:
                failures.append(
                    f"air_metadata module {name} must not reference {bad}: {name}")
        for label, pat in CONSTANTS_FORBIDDEN_SOURCE_PATTERNS:
            if re.search(pat, code):
                failures.append(f"air_metadata module {name} contains forbidden {label}")
        for needle in AIR_METADATA_FORBIDDEN_NEEDLES:
            if needle in text:
                failures.append(
                    f"air_metadata module {name} contains forbidden string {needle!r}")
    return failures


def function_body_module_source_failures(dec_header_text: str, fb_c: str,
                                         fb_h: str) -> list[str]:
    failures: list[str] = []
    header_info = parse_public_decoder_header(dec_header_text)
    declared = (header_info["macros"] | header_info["enum_constants"] |
                header_info["typedefs"] | header_info["functions"])
    for name, text in (("nvmtl_air_function_body.c", fb_c),
                       ("nvmtl_air_function_body.h", fb_h)):
        code = _strip_c_comments(text)
        scan = re.sub(r'#\s*include\s*[<"]nvmtl_air_decode\.h[>"]', " ", code)
        for token in sorted(set(DECODER_INTERFACE_RE.findall(scan))):
            if token not in FUNCTION_BODY_READONLY_INTERFACES:
                if token in declared:
                    failures.append(
                        f"function_body module {name} must not reference {token}: {name}")
                else:
                    failures.append(
                        f"function_body module {name} references undeclared decoder interface: {token}")
            elif token not in declared:
                failures.append(
                    f"function_body module {name} references undeclared decoder interface: {token}")
        for m in FILE_IO_CALL_RE.finditer(code):
            fn = m.group(0).split("(", 1)[0].strip()
            failures.append(
                f"function_body module {name} contains forbidden file I/O call: {fn}")
        for m in FILE_IO_INCLUDE_RE.finditer(code):
            failures.append(
                f"function_body module {name} contains forbidden file I/O include: {m.group(0)}")
        if re.search(r"\b(?:FILE|DIR|struct\s+stat)\b", code):
            failures.append(f"function_body module {name} references file I/O type")
        for bad in FUNCTION_BODY_FORBIDDEN_TOKENS:
            if bad in code:
                failures.append(
                    f"function_body module {name} must not reference {bad}: {name}")
        for label, pat in CONSTANTS_FORBIDDEN_SOURCE_PATTERNS:
            if re.search(pat, code):
                failures.append(f"function_body module {name} contains forbidden {label}")
        for needle in FUNCTION_BODY_FORBIDDEN_NEEDLES:
            if needle in text:
                failures.append(
                    f"function_body module {name} contains forbidden string {needle!r}")
    return failures


def scan_constants_production_wiring(root: pathlib.Path) -> list[str]:
    failures: list[str] = []
    plugin_dir = root / "src" / "nmplugin"
    if not plugin_dir.is_dir():
        return ["missing src/nmplugin directory"]
    for p in sorted(plugin_dir.iterdir()):
        if not p.is_file() or p.suffix not in (".c", ".h", ".m", ".mm"):
            continue
        rel = p.relative_to(root).as_posix()
        text = p.read_text(encoding="utf-8", errors="replace")
        # Wiring checks run before allowed-module special branches.
        if rel not in ("src/nmplugin/nvmtl_air_constants.c",
                       "src/nmplugin/nvmtl_air_constants.h") and "nvmtl_air_constants" in text:
            failures.append(
                f"unexpected constants module reference in production file: {p.name}")
        if rel not in AIR_METADATA_SOURCE_PATHS and air_metadata_reference(text):
            failures.append(
                f"unexpected air_metadata module reference in production file: {p.name}")
        if rel not in FUNCTION_BODY_SOURCE_PATHS and function_body_reference(text):
            failures.append(
                f"unexpected function_body module reference in production file: {p.name}")
    return failures


def audit_constants_object(root: pathlib.Path, failures: list[str]) -> None:
    cc = os.environ.get("CC", "cc")
    with tempfile.TemporaryDirectory(prefix="item318-constants-obj-") as td:
        obj = pathlib.Path(td) / "nvmtl_air_constants.o"
        proc = subprocess.run(
            [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
             "-I", str(root / "src" / "nmplugin"), "-c",
             str(root / "src" / "nmplugin" / "nvmtl_air_constants.c"),
             "-o", str(obj)], cwd=str(root), text=True,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
        if proc.returncode != 0:
            failures.append(
                f"constants module object compile failed: {proc.stderr.strip()[:300]}")
            return
        nm = shutil.which("nm") or "/usr/bin/nm"
        pu = subprocess.run([nm, "-u", str(obj)], text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
        if pu.returncode != 0:
            failures.append("constants module nm -u failed")
        else:
            syms = set()
            for line in pu.stdout.splitlines():
                toks = line.split()
                if not toks:
                    continue
                if len(toks) == 1:
                    syms.add(toks[0])
                elif len(toks) >= 3 and toks[-2] == "U":
                    syms.add(toks[-1])
            extra = sorted(syms - ALLOWED_MEMORY_UNDEFINED)
            if extra:
                failures.append(
                    f"constants module object has non-memory undefined symbols: {extra}")
        pg = subprocess.run([nm, "-g", str(obj)], text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
        if pg.returncode != 0:
            failures.append("constants module nm -g failed")
        else:
            exports = set(re.findall(
                r"(?m)^[0-9A-Fa-f]+\s+[TDSB]\s+(\S+)\s*$", pg.stdout))
            expected = {"_nvmtl_air_constants_init", "_nvmtl_air_constants_record",
                        "_nvmtl_air_constants_finalize"}
            if exports != expected:
                failures.append(f"constants module exports mismatch: {sorted(exports)}")


def audit_constants_fixtures(failures: list[str]) -> None:
    dec_h = read("src/nmplugin/nvmtl_air_decode.h")
    fixture_c = (
        '#include "nvmtl_air_constants.h"\n'
        'int nv_fixture(const nvmtl_air_sem_type_t *t, nvmtl_air_decode_error_t *e) {\n'
        '    if (!t || !e) return NVMTL_AIR_DECODE_ERR_ARG;\n'
        '    return NVMTL_AIR_DECODE_OK;\n'
        '}\n')
    fixture_h = ('#include "nvmtl_air_decode.h"\n'
                 '#define NV_FIXTURE_MAX NVMTL_AIR_SEM_MAX_TYPES\n')
    if constants_module_source_failures(dec_h, fixture_c, fixture_h):
        failures.append("constants read-only positive fixture failed")
    cases = (
        ("undeclared decoder interface",
         fixture_c + "\n#if 0\nextern int nvmtl_air_decode_undeclared_probe(void);\n#endif\n",
         fixture_h, "undeclared decoder interface: nvmtl_air_decode_undeclared_probe"),
        ("header undeclared decoder interface", fixture_c,
         fixture_h + "\nextern int nvmtl_air_decode_undeclared_hdr_probe(void);\n",
         "undeclared decoder interface: nvmtl_air_decode_undeclared_hdr_probe"),
        ("unexecuted branch file I/O",
         fixture_c + '\nstatic void dead_io(void) { if (0) { extern long write(int, const void *, unsigned long); (void)write(1, "", 0); } }\n',
         fixture_h, "forbidden file I/O call: write"),
        ("header file I/O", fixture_c, fixture_h + "\n#include <stdio.h>\n",
         "forbidden file I/O include"),
    )
    for label, c_text, h_text, needle in cases:
        got = constants_module_source_failures(dec_h, c_text, h_text)
        if not any(needle in msg for msg in got):
            failures.append(
                f"constants fixture {label!r} missing expected failure {needle!r}; got={got}")
    with tempfile.TemporaryDirectory(prefix="item318-constants-wiring-") as td:
        root = pathlib.Path(td)
        plugin = root / "src" / "nmplugin"
        plugin.mkdir(parents=True)
        (plugin / "nvmtl_air_constants.c").write_text(fixture_c, encoding="utf-8")
        (plugin / "nvmtl_air_constants.h").write_text(fixture_h, encoding="utf-8")
        if scan_constants_production_wiring(root):
            failures.append("constants wiring positive fixture failed")
        for name in ("NVMTLLibraryLoad.m", "nvmtl_air_gateway.c",
                     "nvmtl_air_loader_strict.c"):
            path = plugin / name
            path.write_text("/* negative fixture */ nvmtl_air_constants_init\n", encoding="utf-8")
            got = scan_constants_production_wiring(root)
            if not any(name in msg and "unexpected constants module reference" in msg
                       for msg in got):
                failures.append(f"wiring fixture {name} not rejected; got={got}")
            path.unlink()


_AIR_METADATA_FIXTURE_C = (
    '#include "air_metadata.h"\n'
    'int nv_fixture(const nvmtl_air_sem_md_t *md, nvmtl_air_decode_error_t *err) {\n'
    '    if (!md || !err) return NVMTL_AIR_DECODE_ERR_ARG;\n'
    '    return NVMTL_AIR_DECODE_OK;\n'
    '}\n')
_AIR_METADATA_FIXTURE_H = ('#include "nvmtl_air_decode.h"\n'
                           '#define NV_FIXTURE_MAX NVMTL_AIR_SEM_MAX_STRING\n')


def audit_air_metadata_fixtures(failures: list[str]) -> None:
    dec_h = read("src/nmplugin/nvmtl_air_decode.h")
    if air_metadata_module_source_failures(dec_h, _AIR_METADATA_FIXTURE_C,
                                            _AIR_METADATA_FIXTURE_H):
        failures.append("air_metadata read-only positive fixture failed")
    cases = (
        ("undeclared decoder interface",
         _AIR_METADATA_FIXTURE_C +
         "\n#if 0\nextern int nvmtl_air_decode_undeclared_probe(void);\n#endif\n",
         _AIR_METADATA_FIXTURE_H,
         "undeclared decoder interface: nvmtl_air_decode_undeclared_probe"),
        ("header undeclared decoder interface", _AIR_METADATA_FIXTURE_C,
         _AIR_METADATA_FIXTURE_H +
         "\nextern int nvmtl_air_decode_undeclared_hdr_probe(void);\n",
         "undeclared decoder interface: nvmtl_air_decode_undeclared_hdr_probe"),
        ("unexecuted branch file I/O",
         _AIR_METADATA_FIXTURE_C +
         '\nstatic void dead_io(void) { if (0) { extern long write(int, const void *, unsigned long); (void)write(1, "", 0); } }\n',
         _AIR_METADATA_FIXTURE_H, "forbidden file I/O call: write"),
        ("header file I/O", _AIR_METADATA_FIXTURE_C,
         _AIR_METADATA_FIXTURE_H + "\n#include <stdio.h>\n",
         "forbidden file I/O include"),
    )
    for label, c_text, h_text, needle in cases:
        got = air_metadata_module_source_failures(dec_h, c_text, h_text)
        if not any(needle in msg for msg in got):
            failures.append(
                f"air_metadata fixture {label!r} missing expected failure {needle!r}; got={got}")
    with tempfile.TemporaryDirectory(prefix="item318-air-metadata-wiring-") as td:
        root = pathlib.Path(td)
        plugin = root / "src" / "nmplugin"
        plugin.mkdir(parents=True)
        (plugin / "nvmtl_air_decode.h").write_text(dec_h, encoding="utf-8")
        (plugin / "air_metadata.c").write_text(_AIR_METADATA_FIXTURE_C, encoding="utf-8")
        (plugin / "air_metadata.h").write_text(_AIR_METADATA_FIXTURE_H, encoding="utf-8")
        if scan_constants_production_wiring(root):
            failures.append("air_metadata wiring positive fixture failed")
        for name in ("NVMTLLibraryLoad.m", "nvmtl_air_gateway.c",
                     "nvmtl_air_loader_strict.c"):
            path = plugin / name
            path.write_text("/* negative fixture */ nvmtl_air_metadata_init\n", encoding="utf-8")
            got = scan_constants_production_wiring(root)
            if not any(name in msg and "unexpected air_metadata module reference" in msg
                       for msg in got):
                failures.append(f"air_metadata wiring fixture {name} not rejected; got={got}")
            path.unlink()


_FUNCTION_BODY_FIXTURE_C = (
    '#include "nvmtl_air_function_body.h"\n'
    'int nv_fixture(const nvmtl_air_sem_module_t *mod, nvmtl_air_sem_type_t *ty)\n'
    '{\n'
    '    if (!mod || !ty) return 0;\n'
    '    return 0;\n'
    '}\n')
_FUNCTION_BODY_FIXTURE_H = ('#include "nvmtl_air_decode.h"\n'
                            '#define NV_FIXTURE_MAX 1\n')


def audit_function_body_fixtures(failures: list[str]) -> None:
    dec_h = read("src/nmplugin/nvmtl_air_decode.h")
    if function_body_module_source_failures(dec_h, _FUNCTION_BODY_FIXTURE_C,
                                            _FUNCTION_BODY_FIXTURE_H):
        failures.append("function_body read-only positive fixture failed")
    cases = (
        ("undeclared decoder interface",
         _FUNCTION_BODY_FIXTURE_C +
         "\n#if 0\nextern int nvmtl_air_decode_undeclared_probe(void);\n#endif\n",
         _FUNCTION_BODY_FIXTURE_H,
         "undeclared decoder interface: nvmtl_air_decode_undeclared_probe"),
        ("header undeclared decoder interface", _FUNCTION_BODY_FIXTURE_C,
         _FUNCTION_BODY_FIXTURE_H +
         "\nextern int nvmtl_air_decode_undeclared_hdr_probe(void);\n",
         "undeclared decoder interface: nvmtl_air_decode_undeclared_hdr_probe"),
        ("unexecuted branch file I/O",
         _FUNCTION_BODY_FIXTURE_C +
         '\nstatic void dead_io(void) { if (0) { extern long write(int, const void *, unsigned long); (void)write(1, "", 0); } }\n',
         _FUNCTION_BODY_FIXTURE_H, "forbidden file I/O call: write"),
        ("header file I/O", _FUNCTION_BODY_FIXTURE_C,
         _FUNCTION_BODY_FIXTURE_H + "\n#include <stdio.h>\n",
         "forbidden file I/O include"),
    )
    for label, c_text, h_text, needle in cases:
        got = function_body_module_source_failures(dec_h, c_text, h_text)
        if not any(needle in msg for msg in got):
            failures.append(
                f"function_body fixture {label!r} missing expected failure {needle!r}; got={got}")
    with tempfile.TemporaryDirectory(prefix="item318-function-body-wiring-") as td:
        root = pathlib.Path(td)
        plugin = root / "src" / "nmplugin"
        plugin.mkdir(parents=True)
        (plugin / "nvmtl_air_decode.h").write_text(dec_h, encoding="utf-8")
        (plugin / "nvmtl_air_function_body.c").write_text(
            _FUNCTION_BODY_FIXTURE_C, encoding="utf-8")
        (plugin / "nvmtl_air_function_body.h").write_text(
            _FUNCTION_BODY_FIXTURE_H, encoding="utf-8")
        if scan_constants_production_wiring(root):
            failures.append("function_body wiring positive fixture failed")
        for name in ("NVMTLLibraryLoad.m", "nvmtl_air_gateway.c",
                     "nvmtl_air_loader_strict.c"):
            path = plugin / name
            path.write_text("/* negative fixture */ nvmtl_afb_body_begin\n", encoding="utf-8")
            got = scan_constants_production_wiring(root)
            if not any(name in msg and
                       "unexpected function_body module reference in production file" in msg
                       for msg in got):
                failures.append(f"function_body wiring fixture {name} not rejected; got={got}")
            path.unlink()


def audit_sources(failures: list[str]) -> None:
    gate_h = read("src/nmplugin/nvmtl_air_gateway.h")
    gate_c = read("src/nmplugin/nvmtl_air_gateway.c")
    strict_c = read("src/nmplugin/nvmtl_air_loader_strict.c")
    strict_h = read("src/nmplugin/nvmtl_air_loader_strict.h")
    strict_compile_c = read("src/nmplugin/nvmtl_air_strict_compile.c")
    strict_compile_h = read("src/nmplugin/nvmtl_air_strict_compile.h")
    native_loader_c = read("src/nmplugin/nvmtl_air_nir_loader.c")
    library_load = read("src/nmplugin/NVMTLLibraryLoad.m")
    main_m = read("src/nmplugin/NVMTLObjects.m")
    device_m = read("src/nmplugin/NVMTLDevice.m")
    gl_m = read("src/nmplugin/NVMTLGL.m")
    vendor_m = read("src/nmplugin/NVMTLVendorCompiler.m")
    objects_h = read("src/nmplugin/NVMTLObjects.h")
    build_sh = read("src/nmplugin/build.sh")
    makefile = read("Makefile")
    ci = read("tools/nullarc_offline_ci.py")
    cache_ver = read("src/nmplugin/nvmtl_cache_version.h")
    cache_rec = read("src/nmplugin/nvmtl_cache_rec.h")
    decode_h = read("src/nmplugin/nvmtl_air_decode.h")
    decode_c = read("src/nmplugin/nvmtl_air_decode.c")
    constants_c = read("src/nmplugin/nvmtl_air_constants.c")
    constants_h = read("src/nmplugin/nvmtl_air_constants.h")
    air_c = read("src/nmplugin/air_metadata.c")
    air_h = read("src/nmplugin/air_metadata.h")
    fb_c = read("src/nmplugin/nvmtl_air_function_body.c")
    fb_h = read("src/nmplugin/nvmtl_air_function_body.h")
    audit_tool = read("tools/audit_native_g2_dependencies.py")

    failures.extend(constants_module_source_failures(decode_h, constants_c, constants_h))
    failures.extend(air_metadata_module_source_failures(decode_h, air_c, air_h))
    failures.extend(function_body_module_source_failures(decode_h, fb_c, fb_h))
    failures.extend(scan_constants_production_wiring(ROOT))
    audit_constants_object(ROOT, failures)
    audit_constants_fixtures(failures)
    audit_air_metadata_fixtures(failures)
    audit_function_body_fixtures(failures)

    for tok in (
        "#define NVMTL_AIR_GATEWAY_ABI_VERSION      3u",
        "#define NVMTL_AIR_GATEWAY_DECODER_REVISION 4u",
        "#define NVMTL_AIR_GATEWAY_DECODER_ID_V3    0x00010004u",
        "#define NVMTL_AIR_GATEWAY_CACHE_NAMESPACE  \"air-cache-gateway-v3\"",
        "#define NVMTL_AIR_GATEWAY_RECORD_KIND      0x4759u",
        "#define NVMTL_AIR_GATEWAY_PAYLOAD_MAGIC    \"AGW3\"",
        "#define NVMTL_AIR_GATEWAY_PAYLOAD_VERSION  3u",
        "nullarc_air_gateway_bytes_to_text_auto(",
        "nullarc_air_gateway_cache_key_auto(",
        "constant VS/PS",
        "FLOAT_VECTOR",
    ):
        if tok not in gate_h:
            failures.append(f"gateway v2 header missing token: {tok!r}")
    for tok in (
        "nvmtl_air_decode_semantic(air, air_size",
        "nvmtl_air_decode_semantic_ex(air, air_size",
        "NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR",
        "gw_guard_vertex_output(",
        "gw_guard_fragment_buffer_desc(",
        "air.position",
        "size != 16",
        "align != 16",
        "nullarc_air_gateway_bytes_to_text_auto",
    ):
        if tok not in gate_c:
            failures.append(f"gateway v2 source missing token: {tok!r}")

    for name, text in (("gateway", gate_c + gate_h), ("strict loader", strict_c + strict_h),
                       ("strict compile", strict_compile_c + strict_compile_h)):
        for bad, pat in (
            ("dlopen", r"\bdlopen\s*\("),
            ("dlsym", r"\bdlsym\s*\("),
            ("posix_spawn", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
            ("popen/system", r"\b(?:popen|system)\s*\("),
            ("getenv", r"\b(?:getenv|setenv|unsetenv)\s*\("),
            ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
            ("LLVM include", r'#\s*include\s*[<"]llvm'),
            ("Vulkan include", r'#\s*include\s*[<"]vulkan'),
            ("dlfcn include", r'#\s*include\s*[<"]dlfcn\.h'),
            ("spawn include", r'#\s*include\s*[<"]spawn\.h'),
            ("IOKit include", r'#\s*include\s*[<"]IOKit'),
        ):
            if re.search(pat, text):
                failures.append(f"{name} must not contain {bad}")
        for needle in ("libLLVM", "air-opt", "libvulkan", "libnvmtl_translate",
                       "NVMTL_CACHE_KIND_AIR_TEXT"):
            if needle in text:
                failures.append(f"{name} must not reference {needle!r}")

    for tok in (
        '#define NVMTL_AIR_STRICT_ENV "NVMTL_AIR_STRICT"',
        "nvmtl_air_strict_gate_selected(const char *value)",
        "nvmtl_air_strict_air_to_text(",
        "nvmtl_air_strict_air_to_text_expected(",
        "nvmtl_air_strict_result_free(",
        "nvmtl_air_strict_stage_from_name(const char *stage_name)",
        "NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME",
    ):
        if tok not in strict_h:
            failures.append(f"strict loader header missing token: {tok!r}")
    for tok in (
        "value[0] == '1' && value[1] == '\\0'",
        "nullarc_air_gateway_bytes_to_text_auto(",
        "NVMTL_AIR_GATEWAY_GUARD_STAGE",
        "NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH",
        "nullarc_air_gateway_free(&result->gw)",
    ):
        if tok not in strict_c:
            failures.append(f"strict loader source missing token: {tok!r}")
    for tok in (
        "NVMTL_AIR_STRICT_COMPILE_MAGIC",
        "NVMTL_AIR_STRICT_COMPILE_VERSION",
        "NVMTL_AIR_STRICT_NATIVE_COMPUTE",
        "NVMTL_AIR_STRICT_NATIVE_GRAPHICS",
        "nvmtl_air_strict_compile_expected(",
        "nvmtl_air_strict_compile_serialize(",
        "nvmtl_air_strict_compile_result_free(",
    ):
        if tok not in strict_compile_h:
            failures.append(f"strict compile header missing token: {tok!r}")
    for tok in (
        "nvmtl_air_strict_air_to_text_expected(",
        "nvmtl_air_nir_strict_selection_push(",
        "nvmtl_air_nir_strict_selection_pop(",
        "nvmtl_air_nir_compile_ex(",
        "nvmtl_air_nir_compile_graphics_ex(",
        "NVMTL_AIR_NIR_ERR_COMPILE",
        "nvmtl_air_nir_compiled_free(",
        "nvmtl_air_nir_graphics_result_free(",
        "sc_compute_isa_ok(",
        "sc_graphics_isa_ok(",
        "NVMTL_AIR_STRICT_NATIVE_COMPUTE",
        "NVMTL_AIR_STRICT_NATIVE_GRAPHICS",
    ):
        if tok not in strict_compile_c:
            failures.append(f"strict compile source missing token: {tok!r}")
    for tok in (
        "nvmtl_air_nir_compile_ex(",
        "nvmtl_air_nir_compile_graphics_ex(",
        "nvmtl_air_nir_compile_graphics_g2_ex(",
        "nvmtl_air_nir_strict_selection_push(",
        "nvmtl_air_nir_strict_selection_pop(",
        "dlopen(path, RTLD_NOW | RTLD_LOCAL)",
    ):
        if tok not in native_loader_c:
            failures.append(f"native compiler loader missing token: {tok!r}")

    # Production wiring and order.
    for tok in (
        '#include "nvmtl_air_loader_strict.h"',
        '#include "nvmtl_air_strict_compile.h"',
        "nvmtl_air_strict_gate_selected(getenv(NVMTL_AIR_STRICT_ENV))",
        "nvmtl_air_strict_air_to_text(",
        "nvmtl_air_strict_air_to_text_expected(",
        "nvmtl_air_strict_compile_expected(",
        "nvmtl_air_strict_compile_serialize(",
        "nvmtl_air_strict_compile_result_free(",
        "static int nvmtl_air_native_only(void)",
        "strict AIR: function constant specialization is not supported",
        "strict AIR: visible-function linking is not supported (no legacy translator fallback)",
        "strict AIR: dynamic-library linking is not supported (no legacy translator fallback)",
        "strict AIR: sampler/threadgroup specialization is not supported (no legacy translator fallback)",
        "strict AIR: sampler/A8 specialization is not supported (no legacy translator fallback)",
        "strict AIR mode: mesh pipeline state bootstrap is not supported (no legacy SPIR-V/translator fallback)",
        "legacy translator dlopen refused",
        "if (!nvmtl_air_strict_enabled() && !nvmtl_xlate_ready()) return nil;",
        "if (nvmtl_air_strict_enabled()) return NO;",
        "BOOL nvmtl_needs_visible_link(NSString *air, NSString *why)\n{\n    if (nvmtl_air_strict_enabled()) return NO;",
        "if (nvmtl_air_strict_enabled()) {\n        static _Atomic int said;",
    ):
        if tok not in library_load:
            failures.append(f"NVMTLLibraryLoad.m missing Item 318 token: {tok!r}")
    totext = library_load.find("static NSString *nvmtl_air_to_text(NSData *air) {")
    strict_branch = library_load.find("nvmtl_air_strict_to_text(air, nil, nil)", totext)
    legacy_cache = library_load.find("nvmtl_aircache_path(air)", totext)
    llvm = library_load.find("nvmtl_air_in_memory(air)", totext)
    airopt = library_load.find("nvmtl_run_air_opt(", totext)
    if not (totext >= 0 and strict_branch > totext and legacy_cache > strict_branch and
            llvm > strict_branch and airopt > strict_branch):
        failures.append("strict branch must precede legacy cache/LLVM/air-opt in nvmtl_air_to_text")
    compile_pos = library_load.find("NSData *nvmtl_compile_library_entry(")
    compile_strict = library_load.find("nvmtl_air_strict_compile_expected(", compile_pos)
    compile_ready = library_load.find("nvmtl_xlate_ready()", compile_pos)
    compile_xlate = library_load.find("xlate(ll.UTF8String", compile_pos)
    if not (compile_pos >= 0 and compile_strict > compile_pos and compile_ready > compile_strict and
            compile_xlate > compile_strict):
        failures.append("compile entry must call the strict compile adapter before xlate_ready/legacy translation")
    xlate_fn = library_load.find("static int nvmtl_xlate_ready(void) {")
    xlate_guard = library_load.find("if (nvmtl_air_strict_enabled())", xlate_fn)
    xlate_dlopen = library_load.find("dlopen(xpath", xlate_fn)
    if not (xlate_fn >= 0 and xlate_guard > xlate_fn and xlate_dlopen > xlate_guard):
        failures.append("nvmtl_xlate_ready must refuse legacy translator dlopen in strict mode")
    airopt_fn = library_load.find("static BOOL nvmtl_run_air_opt(")
    airopt_guard = library_load.find("if (nvmtl_air_strict_enabled()) return NO;", airopt_fn)
    airopt_spawn = library_load.find("posix_spawn(&child", airopt_fn)
    if not (airopt_fn >= 0 and airopt_guard > airopt_fn and airopt_spawn > airopt_guard):
        failures.append("nvmtl_run_air_opt must refuse air-opt spawn in strict mode")
    llvm_fn = library_load.find("static BOOL nvmtl_bitcode_reader_ready(void) {")
    llvm_guard = library_load.find("if (nvmtl_air_strict_enabled()) return NO;", llvm_fn)
    llvm_dlopen = library_load.find("dlopen(path.fileSystemRepresentation", llvm_fn)
    if not (llvm_fn >= 0 and llvm_guard > llvm_fn and llvm_dlopen > llvm_guard):
        failures.append("nvmtl_bitcode_reader_ready must refuse libLLVM dlopen in strict mode")

    # Every legacy translator/SPIR-V specialization/linking edge in
    # NVMTLLibraryLoad.m must fail closed at its top before any xlate access.
    legacy_guards = (
        ("NSData *nvmtl_translate_with_fc(NSString *ll",
         "strict AIR: function constant specialization is not supported",
         "nvmtl_xlate_ready()", "nvmtl_translate_with_fc"),
        ("NSData *nvmtl_translate_with_fc_cached(NSString *ll",
         "strict AIR: function constant specialization is not supported",
         "nvmtl_xlate_ready()", "nvmtl_translate_with_fc_cached"),
        ("static NSData *nvmtl_translate_link_cached(",
         "strict AIR: visible-function linking is not supported",
         "nvmtl_xlate_ready()", "nvmtl_translate_link_cached"),
        ("NSData *nvmtl_translate_variant_uncached(NVMTLFunction",
         "strict AIR: sampler/threadgroup specialization is not supported",
         "nvmtl_xlate_ready()", "nvmtl_translate_variant_uncached"),
        ("NSData *nvmtl_translate_variant(NVMTLFunction *fn",
         "strict AIR: sampler/threadgroup specialization is not supported",
         "nvmtl_xlate_ready()", "nvmtl_translate_variant"),
        ("NSData *nvmtl_translate_samplers(NVMTLFunction *fn",
         "strict AIR: sampler/A8 specialization is not supported",
         "nvmtl_xlate_ready()", "nvmtl_translate_samplers"),
        ("id<MTLFunction> nvmtl_link_stage(",
         "strict AIR: dynamic-library linking is not supported",
         "nvmtl_xlate_ready()", "nvmtl_link_stage"),
        ("static NVMTLFunction *nvmtl_link_dylibs(",
         "strict AIR: dynamic-library linking is not supported",
         "xlate_link_ext", "nvmtl_link_dylibs"),
    )
    for fn_marker, guard_marker, legacy_marker, label in legacy_guards:
        pos = library_load.find(fn_marker)
        guard = library_load.find(guard_marker, pos)
        legacy = library_load.find(legacy_marker, pos)
        if not (pos >= 0 and guard > pos and legacy > guard):
            failures.append(f"{label} must refuse legacy translator/linking in strict mode before {legacy_marker}")
    mesh_fn = library_load.find("- (id<MTLRenderPipelineState>)newRenderPipelineStateWithMeshDescriptor:")
    mesh_guard = library_load.find("strict AIR mode: mesh pipeline state bootstrap is not supported", mesh_fn)
    mesh_legacy = library_load.find("nvmtl_xlate_ready()", mesh_fn)
    if not (mesh_fn >= 0 and mesh_guard > mesh_fn and mesh_legacy > mesh_guard):
        failures.append("mesh pipeline entry must fail closed in strict mode before legacy mesh lowering")

    # Objective-C library/function creation: strict mode never defers or falls
    # back on refusal/missing compiler (no mesh/dyld/visible/__entry_ path).
    plain_fn = main_m.find("- (id<MTLFunction>)newFunctionWithName:(NSString *)name {")
    plain_strict = main_m.find("if (nvmtl_air_native_only()) {", plain_fn)
    plain_mesh = main_m.find('if (spv && ([_stages[name] isEqualToString:@"mesh"]', plain_fn)
    plain_dyld = main_m.find('@air.dyld_lib_table', plain_fn)
    plain_vlink = main_m.find("nvmtl_needs_visible_link(_airs[name]", plain_fn)
    plain_entry = main_m.find('[name hasPrefix:@"__entry_"]', plain_fn)
    if not (plain_fn >= 0 and plain_strict > plain_fn and
            plain_mesh > plain_strict and plain_dyld > plain_strict and
            plain_vlink > plain_strict and plain_entry > plain_strict):
        failures.append("newFunctionWithName must compile strictly before every deferred/legacy branch")
    for tok in ("strict AIR mode refused function",
                "no legacy translator fallback", "return nil;"):
        if tok not in main_m[plain_strict:plain_strict + 1500]:
            failures.append(f"newFunctionWithName strict branch missing token: {tok!r}")
    cv_fn = main_m.find("- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:")
    cv_strict = main_m.find("if (nvmtl_air_native_only()) {", cv_fn)
    cv_vis = main_m.find("if (!spv && _airs[name]) {", cv_fn)
    cv_fc = main_m.find("nvmtl_translate_with_fc_cached(", cv_fn)
    if not (cv_fn >= 0 and cv_strict > cv_fn and cv_vis > cv_strict and cv_fc > cv_strict):
        failures.append("newFunctionWithName:constantValues: must fail closed in strict mode before deferred/specialization paths")
    if "strict AIR mode refused constant specialization" not in main_m[cv_strict:cv_strict + 1500]:
        failures.append("constantValues strict branch must refuse function-constant specialization")
    if "nvmtl_air_strict_" in main_m:
        failures.append("library implementation must use the scoped nvmtl_air_native_only guard helper")

    # Objective-C pipeline entries: strict mode refuses before GL rewrite,
    # linker or Vulkan/RADV bootstrap, including non-NVSC/absent functions.
    for tok in ("nvmtl_air_native_only", "nvmtl_strict_render_pipeline_why",
                "nvmtl_strict_compute_pipeline_why",
                "strict AIR mode: render pipeline refused",
                "strict AIR mode: compute pipeline refused"):
        if tok not in device_m:
            failures.append(f"NVMTLDevice.m missing strict pipeline fail-closed token: {tok!r}")
    render_fn = device_m.find("- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)err {")
    render_guard = device_m.find("if (nvmtl_air_native_only())", render_fn)
    render_gl = device_m.find("nvmtl_gl_rewrite_descriptor(d, err)", render_fn)
    render_vk = device_m.find("nvmtl_vk_init()", render_fn)
    if not (render_fn >= 0 and render_guard > render_fn and
            render_gl > render_guard and render_vk > render_guard):
        failures.append("render pipeline error entry must fail closed before GL rewrite and Vulkan init")
    ropts_fn = device_m.find("- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)o")
    ropts_guard = device_m.find("if (nvmtl_air_native_only())", ropts_fn)
    ropts_gl = device_m.find("nvmtl_gl_rewrite_descriptor", ropts_fn)
    if not (ropts_fn >= 0 and ropts_guard > ropts_fn and ropts_gl > ropts_guard):
        failures.append("render pipeline options/reflection entry must fail closed before GL rewrite")
    cfn_fn = device_m.find("- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn error:(NSError **)err {")
    cfn_guard = device_m.find("if (nvmtl_air_native_only())", cfn_fn)
    cfn_vk = device_m.find("nvmtl_vk_init()", cfn_fn)
    if not (cfn_fn >= 0 and cfn_guard > cfn_fn and cfn_vk > cfn_guard):
        failures.append("compute pipeline function entry must fail closed before Vulkan init")
    cdesc_fn = device_m.find("- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)o")
    cdesc_guard = device_m.find("if (nvmtl_air_native_only())", cdesc_fn)
    cdesc_log = device_m.find("nvmtl_log_compute_descriptor(d)", cdesc_fn)
    cdesc_link = device_m.find("nvmtl_link_kernel(", cdesc_fn)
    if not (cdesc_fn >= 0 and cdesc_guard > cdesc_fn and
            cdesc_log > cdesc_guard and cdesc_link > cdesc_guard):
        failures.append("compute pipeline descriptor entry must fail closed before logging/linking")
    if "nvmtl_air_strict_" in device_m:
        failures.append("NVMTLDevice.m must use the scoped nvmtl_air_native_only guard helper")
    if "if (nvmtl_air_strict_enabled())" not in gl_m or "GL lowering disabled in strict AIR mode" not in gl_m:
        failures.append("NVMTLGL.m must guard indirect GPUCompiler libLLVM lowering in strict mode")
    vendor_enabled_fn = vendor_m.find("static bool nvmtl_vendor_enabled(void) {")
    vendor_guard = vendor_m.find("if (nvmtl_air_native_only()) return false;", vendor_enabled_fn)
    vendor_getenv = vendor_m.find('getenv("NVMTL_VENDOR_COMPILER")', vendor_enabled_fn)
    vendor_dlopen = vendor_m.find("dlopen(", vendor_enabled_fn)
    if not (vendor_enabled_fn >= 0 and vendor_guard > vendor_enabled_fn and
            vendor_getenv > vendor_guard and vendor_dlopen > vendor_guard):
        failures.append("NVMTLVendorCompiler.m must disable its optional compiler path in strict mode before getenv/dlopen")
    include_load = device_m.find('#import "NVMTLLibraryLoad.m"')
    include_vendor = device_m.find('#import "NVMTLVendorCompiler.m"')
    if not (include_load >= 0 and include_vendor > include_load):
        failures.append("NVMTLLibraryLoad.m must be included before NVMTLVendorCompiler.m for the scoped guard helper")
    if "nvmtl_air_decode" in library_load:
        failures.append("NVMTLLibraryLoad.m must not call the decoder directly")
    # Strict mode must not touch legacy AIR text cache or index cache.
    for tok in (
        "if (!nvmtl_air_strict_enabled() && !nvmtl_xlate_ready()) return nil;",
        "if (nvmtl_air_strict_enabled()) {\n        NSMutableArray *rec = [NSMutableArray new]",
        "|| nvmtl_air_strict_enabled()) return nil;",
    ):
        if tok not in library_load:
            failures.append(f"legacy cache isolation token missing: {tok!r}")
    # Default compatibility: legacy cold-decode anchors and cache contract remain.
    for anchor in ("air-runtime/libLLVM.dylib", "LLVMParseBitcodeInContext2", "NVMTL_AIR_OPT"):
        if anchor not in library_load:
            failures.append(f"legacy cold-decode anchor missing: {anchor!r}")
    if '#define NVMTL_CACHE_CONTRACT_VERSION "a1"' not in cache_ver:
        failures.append("NVMTL_CACHE_CONTRACT_VERSION must remain a1")
    if "NVMTL_CACHE_KIND_AIR_TEXT = 3" not in cache_rec:
        failures.append("NVMTL_CACHE_KIND_AIR_TEXT must remain kind 3")
    if "nvmtl_cache_load_record(cache, NVMTL_CACHE_KIND_AIR_TEXT, NVMTL_AIR_TEXT_MAX_BYTES, NO)" not in library_load:
        failures.append("legacy AIR text cache lookup changed")
    defaults = library_load.split(
        "static const struct { const char *key; const char *val; int use_progname; } defaults[] = {", 1
    )
    if len(defaults) != 2 or "NVMTL_AIR_STRICT" in defaults[1].split("};", 1)[0]:
        failures.append("NVMTL_AIR_STRICT must not be auto-enabled by native opt-in defaults")
    # Standalone device gate unchanged / not referenced by new sources.
    for rel in ("src/nmplugin/nvmtl_air_gateway.c", "src/nmplugin/nvmtl_air_gateway.h",
                "src/nmplugin/nvmtl_air_loader_strict.c", "src/nmplugin/nvmtl_air_loader_strict.h",
                "src/nmplugin/NVMTLLibraryLoad.m"):
        if "NVMTL_RENDER_G2_STANDALONE" in read(rel) or "nvmtl_g2_standalone_parse_gate" in read(rel):
            failures.append(f"standalone device gate must remain unreferenced by Item 318: {rel}")

    # Build wiring: both TUs compiled and linked.
    for tok in ("nvmtl_air_gateway", "nvmtl_air_loader_strict", "nvmtl_air_strict_compile",
                '"$OUT/nvmtl_air_gateway.o"', '"$OUT/nvmtl_air_loader_strict.o"',
                '"$OUT/nvmtl_air_strict_compile.o"'):
        if tok not in build_sh:
            failures.append(f"build.sh missing Item 318 token: {tok!r}")
    for rel in ("src/nmplugin/nvmtl_air_gateway.c", "src/nmplugin/nvmtl_air_gateway.h",
                "src/nmplugin/nvmtl_air_loader_strict.c", "src/nmplugin/nvmtl_air_loader_strict.h",
                "src/nmplugin/nvmtl_air_strict_compile.c", "src/nmplugin/nvmtl_air_strict_compile.h"):
        if f'"{rel}"' not in audit_tool:
            failures.append(f"dependency audit core list missing {rel}")
    for rel in ("tests/test_item316_air_real_decode.py", "tests/test_item317_air_cache_gateway.py"):
        txt = read(rel)
        if "nvmtl_air_strict_compile.c" not in txt or "nvmtl_air_strict_compile.h" not in txt:
            failures.append(f"scoped consumer audit missing strict compile allowlist: {rel}")
    if "nvmtl_air_decode_semantic_ex" not in decode_h:
        failures.append("decoder extended API anchor missing")
    if "NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR" not in decode_c:
        failures.append("decoder FLOAT_VECTOR implementation anchor missing")

    # Scoped consumer audit: no other production file references gateway/
    # strict loader/decoder.
    for p in sorted((ROOT / "src" / "nmplugin").iterdir()):
        if p.suffix not in (".c", ".h", ".m", ".mm"):
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        # Wiring checks run before allowed-module / decoder / scoped skips.
        if p.name not in ("nvmtl_air_constants.c", "nvmtl_air_constants.h") and "nvmtl_air_constants" in text:
            failures.append(f"unexpected constants module reference in production file: {p.name}")
        if p.name not in ("air_metadata.c", "air_metadata.h") and air_metadata_reference(text):
            failures.append(f"unexpected air_metadata module reference in production file: {p.name}")
        if (p.name not in ("nvmtl_air_function_body.c", "nvmtl_air_function_body.h")
                and function_body_reference(text)):
            failures.append(f"unexpected function_body module reference in production file: {p.name}")
        if p.name in ("nvmtl_air_decode.c", "nvmtl_air_decode.h",
                      "nvmtl_air_gateway.c", "nvmtl_air_gateway.h",
                      "nvmtl_air_loader_strict.c", "nvmtl_air_loader_strict.h",
                      "nvmtl_air_strict_compile.c", "nvmtl_air_strict_compile.h",
                      "NVMTLLibraryLoad.m", "NVMTLGL.m"):
            continue
        if p.name in ("nvmtl_air_constants.c", "nvmtl_air_constants.h",
                      "air_metadata.c", "air_metadata.h",
                      "nvmtl_air_function_body.c", "nvmtl_air_function_body.h"):
            continue
        if ("nvmtl_air_gateway" in text or "nullarc_air_gateway" in text or
                "NVMTL_AIR_GATEWAY" in text):
            failures.append(f"unexpected gateway reference in production file: {p.name}")
        if "nvmtl_air_decode" in text:
            failures.append(f"unexpected decoder reference in production file: {p.name}")
        if "nvmtl_air_loader_strict" in text or "nvmtl_air_strict_" in text:
            failures.append(f"unexpected strict loader reference in production file: {p.name}")
    if "nvmtl_air_decode" in strict_c or "nvmtl_air_decode" in strict_h:
        failures.append("strict loader must not call decoder directly")
    if "nvmtl_air_decode" in strict_compile_c or "nvmtl_air_decode" in strict_compile_h:
        failures.append("strict compile adapter must not call decoder directly")
    if "nvmtl_air_is_nvsc_blob" not in objects_h:
        failures.append("NVMTLObjects.h missing NVSC strict-result guard helper")
    if device_m.count("nvmtl_air_is_nvsc_blob") < 3:
        failures.append("NVMTLDevice.m must fail closed on NVSC results in compute and render pipeline creation helpers")
    if "nvmtl_xlate_ready" in strict_compile_c or "nvmtl_xlate_ready" in strict_compile_h:
        failures.append("strict compile adapter must not reference legacy translator")

    # Scoped audits updated narrowly and CI/Makefile/doc wiring present.
    item317_audit = read("tests/test_item317_air_cache_gateway.py")
    for tok in ("nvmtl_air_loader_strict.c", "nvmtl_air_loader_strict.h",
                "nullarc_air_gateway_bytes_to_text_auto"):
        if tok not in item317_audit:
            failures.append(f"Item 317 audit missing Item 318 scoped allowlist token: {tok!r}")
    item316_audit = read("tests/test_item316_air_real_decode.py")
    for tok in ("nvmtl_air_loader_strict.c", "nvmtl_air_loader_strict.h",
                "nvmtl_air_decode_semantic_ex", "NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR"):
        if tok not in item316_audit:
            failures.append(f"Item 316 audit missing Item 318 scoped allowlist token: {tok!r}")
    for rel in ("tests/test_item303_air_decode_boundary.py", "tests/test_item303_semantic_audit.py"):
        txt = read(rel)
        if "nvmtl_air_loader_strict.c" not in txt or "nvmtl_air_loader_strict.h" not in txt:
            failures.append(f"Item 303 audit missing strict loader allowlist: {rel}")
    for tok in (
        "test-item318-air-strict-loader",
        "tests/test_item318_air_strict_loader.py",
    ):
        if tok not in makefile:
            failures.append(f"Makefile missing Item 318 token: {tok!r}")
    if not re.search(r"(?m)^check-wave18c:\s*test-item318-air-strict-loader\s*$", makefile):
        failures.append("check-wave18c missing separate Item 318 prerequisite line")
    if "item318-air-strict-loader" not in ci:
        failures.append("offline CI catalog missing item318-air-strict-loader")
    if '"NVMTL_AIR_STRICT"' not in ci:
        failures.append("offline CI STRIPPED_ENV_VARS must include NVMTL_AIR_STRICT")
    doc = read("docs/item318-air-independent-loader.md")
    for tok in (
        "Item 318", "NVMTL_AIR_STRICT", "LLVM-free", "gateway", "cold", "warm",
        "isolated", "legacy", "corrupt", "missing dependency", "unsupported",
        "hand-authored", "Apple", "xcrun", "Mesa", "release", "debug",
        "ASan/UBSan", "limitation", "no decoder", "0x00010003", "air-cache-gateway-v2",
        "native NIR/ACO", "NVSC", "strict compile", "translator",
    ):
        if tok.lower() not in doc.lower():
            failures.append(f"Item 318 doc missing token: {tok!r}")

    # Public-repository privacy: no absolute user/volume paths in new files.
    for rel in ("src/nmplugin/nvmtl_air_gateway.h", "src/nmplugin/nvmtl_air_gateway.c",
                "src/nmplugin/nvmtl_air_loader_strict.h", "src/nmplugin/nvmtl_air_loader_strict.c",
                "tests/test_item318_air_strict_loader.c", "tests/test_item318_air_strict_loader.py",
                "tests/test_item318_forbidden_calls.h", "docs/item318-air-independent-loader.md"):
        text = read(rel)
        for pref in ("/" + "Users" + "/", "/" + "Volumes" + "/"):
            if pref in text:
                failures.append(f"private absolute path in {rel}")


def parse_nm_undefined(text: str) -> set[str]:
    syms: set[str] = set()
    for line in text.splitlines():
        s = line.strip()
        if not s:
            continue
        m = re.match(r"^\s*U\s+(\S+)\s*$", line)
        if m:
            syms.add(m.group(1))
            continue
        tok = s.split()[-1]
        if tok.startswith("_") and len(s.split()) == 1:
            syms.add(tok)
    return syms


def audit_object(path: pathlib.Path, label: str, failures: list[str]) -> None:
    nm = shutil.which("nm") or "/usr/bin/nm"
    proc = run([nm, "-u", str(path)])
    if proc.returncode != 0:
        failures.append(f"nm -u {label} failed: {proc.stdout.strip()}")
        return
    syms = parse_nm_undefined(proc.stdout)
    for sym in sorted(syms):
        if FORBIDDEN_IMPORT_RE.match(sym):
            failures.append(f"{label} has forbidden undefined symbol: {sym}")
    if label == "gateway":
        dec = {s for s in syms if s.startswith("_nvmtl_air_decode")}
        if dec != ALLOWED_GATEWAY_DECODER_IMPORTS:
            failures.append(f"gateway decoder imports mismatch: {sorted(dec)}")
    if label == "strict loader":
        dec = {s for s in syms if s.startswith("_nvmtl_air_decode")}
        if dec:
            failures.append(f"strict loader must not import decoder directly: {sorted(dec)}")
        if not any("nullarc_air_gateway" in s for s in syms):
            failures.append("strict loader imports no gateway symbols")
    print(f"  nm -u {label}: {len(syms)} symbols, no forbidden imports")


def audit_deps(binary: pathlib.Path, label: str, failures: list[str]) -> None:
    ot = run(["otool", "-L", str(binary)])
    if ot.returncode != 0:
        failures.append(f"otool -L {label} failed: {ot.stdout.strip()}")
        return
    deps = []
    for line in ot.stdout.splitlines():
        m = re.match(r"^\s+(\S+)\s+\(compatibility version", line)
        if m:
            deps.append(m.group(1))
    if not deps:
        failures.append(f"otool -L {label} produced no dependencies")
    for dep in deps:
        if dep == "@rpath/libnullarc_air_nir.dylib":
            continue
        if dep.startswith("@rpath/libclang_rt.") and label.startswith("full strict compile"):
            continue
        if not dep.startswith(("/usr/lib/", "/System/Library/")):
            failures.append(f"unexpected {label} dependency: {dep!r}")
        for needle in FORBIDDEN_DEP_SUBSTRINGS:
            if needle in dep:
                failures.append(f"forbidden {label} dependency {dep!r} matches {needle!r}")
    print(f"  otool -L {label}: {', '.join(deps)}")


def audit_plugin_compile_objects(strict_compile_obj: pathlib.Path,
                                 native_loader_obj: pathlib.Path,
                                 failures: list[str]) -> None:
    nm = shutil.which("nm") or "/usr/bin/nm"
    proc = run([nm, "-u", str(strict_compile_obj)])
    if proc.returncode != 0:
        failures.append(f"nm -u strict compile object failed: {proc.stdout.strip()}")
    else:
        syms = parse_nm_undefined(proc.stdout)
        for sym in sorted(syms):
            if FORBIDDEN_IMPORT_RE.match(sym):
                failures.append(f"strict compile object has forbidden undefined symbol: {sym}")
        for need in ("_nvmtl_air_strict_air_to_text_expected",
                     "_nvmtl_air_nir_compile_ex", "_nvmtl_air_nir_compile_graphics_ex"):
            if need not in syms:
                failures.append(f"strict compile object missing expected boundary import {need}")
        if any(s.startswith("_nvmtl_air_decode") for s in syms):
            failures.append("strict compile object must not import decoder directly")
        print(f"  nm -u strict compile: {len(syms)} symbols, native NIR/ACO + strict text only")
    proc = run([nm, "-u", str(native_loader_obj)])
    if proc.returncode != 0:
        failures.append(f"nm -u native compiler loader object failed: {proc.stdout.strip()}")
    else:
        syms = parse_nm_undefined(proc.stdout)
        if not any("dlopen" in s for s in syms):
            failures.append("native compiler loader object does not import dlopen for its frontend")
        for sym in sorted(syms):
            if re.search(r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|xlate|nvmtl_translate|"
                         r"posix_spawn|popen|system|execv|fork", sym, re.I):
                failures.append(f"native compiler loader object has forbidden import: {sym}")
        print(f"  nm -u native compiler loader (plugin/frontend boundary): {len(syms)} symbols, "
              "no LLVM/translator/air-opt import")


def audit_artifact_dependency_tool(path: pathlib.Path, kind: str, label: str,
                                   failures: list[str]) -> None:
    """Audit one built artifact (full plugin bundle or native frontend dylib)
    with the shared dependency tool, independently of the source audit."""
    proc = run([sys.executable, "-B", "tools/audit_native_g2_dependencies.py",
                "--format", "json", "--artifact", f"{kind}={path}"])
    if proc.returncode != 0:
        failures.append(f"dependency artifact audit failed for {label}: {proc.stdout.strip()}")
        return
    try:
        data = json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        failures.append(f"dependency artifact audit JSON malformed for {label}: {exc}")
        return
    entry = data.get("artifacts", {}).get(str(path), {})
    if data.get("ok") is not True or entry.get("ok") is not True:
        failures.append(f"dependency artifact audit not clean for {label}: {entry.get('errors') or data.get('violations')}")
        return
    print(f"  dependency artifact audit {label}: clean ({kind}, nm -u + otool -L)")


def audit_minimal_binary(binary: pathlib.Path, tmp: pathlib.Path,
                         failures: list[str]) -> None:
    ot = run(["otool", "-L", str(binary)])
    if ot.returncode != 0:
        failures.append(f"otool -L minimal strict binary failed: {ot.stdout.strip()}")
    else:
        deps = []
        for line in ot.stdout.splitlines():
            m = re.match(r"^\s+(\S+)\s+\(compatibility version", line)
            if m:
                deps.append(m.group(1))
        if not deps:
            failures.append("otool -L minimal strict binary produced no dependencies")
        for dep in deps:
            if dep == "@rpath/libnullarc_air_nir.dylib":
                continue
            if not dep.startswith(("/usr/lib/", "/System/Library/")):
                failures.append(f"unexpected minimal strict dependency: {dep!r}")
            for needle in FORBIDDEN_DEP_SUBSTRINGS:
                if needle in dep:
                    failures.append(f"forbidden minimal strict dependency {dep!r} matches {needle!r}")
        print(f"  otool -L minimal strict: {', '.join(deps)}")
    env = {"PATH": "/usr/bin:/bin:/usr/sbin:/sbin", "HOME": str(tmp),
           "TMPDIR": str(tmp)}
    r = run([str(binary), str(tmp / "run-root")], env=env)
    if r.returncode != 0:
        failures.append(f"minimal strict production entry failed: rc={r.returncode} {r.stdout.strip()}")
    elif "OK (" not in r.stdout:
        failures.append(f"minimal strict production entry missing OK summary: {r.stdout.strip()}")
    else:
        print("  minimal strict production entry: OK (no translator/LLVM/frontend linked)")


def main() -> int:
    failures: list[str] = []
    audit_sources(failures)
    if failures:
        for msg in failures:
            fail(msg)
        print(f"test_item318_air_strict_loader: {len(failures)} audit violation(s)", file=sys.stderr)
        return 1

    build_root = ROOT / "build"
    build_root.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item318-air-strict-", dir=str(build_root)))
    try:
        cc = os.environ.get("CC", "cc")
        env = dict(os.environ)
        env["ASAN_OPTIONS"] = "detect_leaks=0"
        inc = ["-Isrc/nmplugin", "-include", str(FORBIDDEN_H)]

        # Minimal non-sanitized production objects + binary for link/dependency audit.
        min_objs = {}
        for label, src, extra in (
            ("decoder", "src/nmplugin/nvmtl_air_decode.c", []),
            ("gateway", "src/nmplugin/nvmtl_air_gateway.c", []),
            ("strict", "src/nmplugin/nvmtl_air_loader_strict.c", []),
        ):
            obj = tmp / f"{label}_min.o"
            proc = run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", *inc,
                        *extra, "-c", src, "-o", str(obj)])
            if proc.returncode != 0:
                fail(f"minimal {label} object build failed:\n{proc.stdout}")
                return 1
            min_objs[label] = obj
        audit_object(min_objs["gateway"], "gateway", failures)
        audit_object(min_objs["strict"], "strict loader", failures)
        audit_object(min_objs["decoder"], "decoder", failures)

        # Minimal strict binary uses renamed decoder counters in the real
        # production gateway/strict-loader objects (no frontend/translator/LLVM).
        min_count_objs = {}
        for label, src, extra in (
            ("gateway", "src/nmplugin/nvmtl_air_gateway.c", [
                "-Dnvmtl_air_decode_semantic=gw_test_decode_semantic",
                "-Dnvmtl_air_decode_semantic_ex=gw_test_decode_semantic_ex",
                "-Dnvmtl_air_decode_to_text=gw_test_decode_to_text",
            ]),
            ("strict", "src/nmplugin/nvmtl_air_loader_strict.c", []),
            ("decoder", "src/nmplugin/nvmtl_air_decode.c", []),
        ):
            obj = tmp / f"{label}_min_count.o"
            proc = run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                        *inc, *extra, "-c", src, "-o", str(obj)])
            if proc.returncode != 0:
                fail(f"minimal counted {label} object build failed:\n{proc.stdout}")
                return 1
            min_count_objs[label] = obj
        min_bin = tmp / "item318_strict_min"
        proc = run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                    "-Isrc/nmplugin", "-DITEM318_NO_FRONTEND", str(TEST_C),
                    str(min_count_objs["gateway"]), str(min_count_objs["strict"]),
                    str(min_count_objs["decoder"]), "-o", str(min_bin)])
        if proc.returncode != 0:
            fail(f"minimal strict binary build failed:\n{proc.stdout}")
            return 1
        print(f"  built minimal strict production binary: {min_bin.stat().st_size} bytes")
        audit_minimal_binary(min_bin, tmp, failures)

        sc_audit_obj = tmp / "strict_compile_audit.o"
        proc = run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                    "-Isrc/nmplugin", "-c", "src/nmplugin/nvmtl_air_strict_compile.c",
                    "-o", str(sc_audit_obj)])
        if proc.returncode != 0:
            fail(f"strict compile audit object build failed:\n{proc.stdout}")
            return 1
        nl_audit_obj = tmp / "native_loader_audit.o"
        proc = run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                    "-Isrc/nmplugin", "-c", "src/nmplugin/nvmtl_air_nir_loader.c",
                    "-o", str(nl_audit_obj)])
        if proc.returncode != 0:
            fail(f"native compiler loader audit object build failed:\n{proc.stdout}")
            return 1
        audit_plugin_compile_objects(sc_audit_obj, nl_audit_obj, failures)

        # Full plugin artifact (optional: set ITEM318_PLUGIN_BUNDLE to a built
        # NVMTLDriver bundle) and the native frontend are audited separately.
        plugin_bundle_env = os.environ.get("ITEM318_PLUGIN_BUNDLE", "").strip()
        if plugin_bundle_env:
            plugin_bundle = pathlib.Path(plugin_bundle_env)
            if not plugin_bundle.is_file():
                failures.append(f"ITEM318_PLUGIN_BUNDLE does not exist: {plugin_bundle_env}")
            else:
                audit_artifact_dependency_tool(plugin_bundle, "bundle",
                                               "full Metal plugin bundle", failures)

        # Full ASan/UBSan binary with renamed decoder/native-compiler counters,
        # instrumented dlopen boundary and frontend sources.
        gateway_obj = tmp / "gateway_test.o"
        proc = run([
            cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            *inc,
            "-Dnvmtl_air_decode_semantic=gw_test_decode_semantic",
            "-Dnvmtl_air_decode_semantic_ex=gw_test_decode_semantic_ex",
            "-Dnvmtl_air_decode_to_text=gw_test_decode_to_text",
            "-c", "src/nmplugin/nvmtl_air_gateway.c", "-o", str(gateway_obj),
        ])
        if proc.returncode != 0:
            fail(f"gateway test object build failed:\n{proc.stdout}")
            return 1
        strict_obj = tmp / "strict_test.o"
        proc = run([
            cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            *inc, "-c", "src/nmplugin/nvmtl_air_loader_strict.c", "-o", str(strict_obj),
        ])
        if proc.returncode != 0:
            fail(f"strict loader test object build failed:\n{proc.stdout}")
            return 1
        strict_compile_obj = tmp / "strict_compile_test.o"
        proc = run([
            cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            *inc,
            "-Dnvmtl_air_nir_compile_ex=test_nir_compile_ex",
            "-Dnvmtl_air_nir_compile_graphics_ex=test_nir_compile_graphics_ex",
            "-c", "src/nmplugin/nvmtl_air_strict_compile.c", "-o", str(strict_compile_obj),
        ])
        if proc.returncode != 0:
            fail(f"strict compile test object build failed:\n{proc.stdout}")
            return 1
        native_loader_obj = tmp / "native_loader_test.o"
        proc = run([
            cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-Isrc/nmplugin", "-Ddlopen=test_dlopen", "-Ddlsym=test_dlsym",
            "-c", "src/nmplugin/nvmtl_air_nir_loader.c", "-o", str(native_loader_obj),
        ])
        if proc.returncode != 0:
            fail(f"native compiler loader test object build failed:\n{proc.stdout}")
            return 1
        binary = tmp / "test_item318_air_strict_loader"
        frontend_sources_no_loader = [s for s in FRONTEND_SOURCES
                                      if s != "src/nmplugin/nvmtl_air_nir_loader.c"]
        proc = run([
            cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-ffunction-sections", "-fdata-sections", "-Isrc/nmplugin",
            str(TEST_C), str(gateway_obj), str(strict_obj), str(strict_compile_obj),
            str(native_loader_obj), *frontend_sources_no_loader,
            "-Wl,-dead_strip", "-o", str(binary),
        ])
        if proc.returncode != 0:
            fail(f"full C harness build failed:\n{proc.stdout}")
            return 1

        audit_deps(binary, "full strict compile CPU harness", failures)

        # Dependency source audit (standalone core includes gateway + strict loader).
        audit = run([sys.executable, "-B", "tools/audit_native_g2_dependencies.py",
                     "--format", "json"])
        if audit.returncode != 0:
            failures.append(f"dependency source audit failed: {audit.stdout.strip()}")
        else:
            try:
                data = json.loads(audit.stdout)
                if not data.get("ok"):
                    failures.append("dependency source audit not ok")
                core = data.get("standalone_core", {})
                for rel in ("src/nmplugin/nvmtl_air_gateway.c", "src/nmplugin/nvmtl_air_gateway.h",
                            "src/nmplugin/nvmtl_air_loader_strict.c",
                            "src/nmplugin/nvmtl_air_loader_strict.h",
                            "src/nmplugin/nvmtl_air_strict_compile.c",
                            "src/nmplugin/nvmtl_air_strict_compile.h"):
                    if rel not in core or not core[rel].get("ok"):
                        failures.append(f"dependency source audit missing/not clean: {rel}")
            except json.JSONDecodeError as exc:
                failures.append(f"dependency source audit JSON malformed: {exc}")

        mesa_dir = os.environ.get("MESA_DIR", "").strip()
        mesa_build = os.environ.get("MESA_BUILD", "").strip()
        if mesa_dir and not mesa_build:
            mesa_build = str(pathlib.Path(mesa_dir) / "build")
        frontend_dylib = None
        if mesa_dir:
            frontend_dylib = tmp / "libnullarc_air_nir.dylib"
            genv = dict(env)
            genv["MESA_DIR"] = mesa_dir
            genv["MESA_BUILD"] = mesa_build
            genv["TMPDIR"] = str(tmp)
            proc = run(["sh", str(BUILD_DYLIB), str(frontend_dylib)], env=genv)
            if proc.returncode != 0 or not frontend_dylib.is_file():
                fail(f"could not build libnullarc_air_nir.dylib from MESA_DIR/MESA_BUILD:\n{proc.stdout}")
                return 1
            audit_deps(frontend_dylib, "native frontend dylib (plugin dependency)", failures)
            audit_artifact_dependency_tool(frontend_dylib, "dylib",
                                           "native frontend dylib", failures)

        tmp_root = tmp / "full-root"
        tmp_root.mkdir()
        test_cmd = [str(binary), str(tmp_root)]
        if frontend_dylib:
            test_cmd.append(str(frontend_dylib))
        benv = dict(env)
        benv["PATH"] = "/usr/bin:/bin:/usr/sbin:/sbin"
        benv["HOME"] = str(tmp)
        benv["TMPDIR"] = str(tmp)
        proc = run(test_cmd, env=benv)
        if proc.returncode != 0:
            fail(f"full C harness failed:\n{proc.stdout}")
            return 1
        if "SKIP frontend" in proc.stdout and frontend_dylib is not None:
            fail("frontend compile checks skipped despite MESA_DIR being set")
            return 1
        print(proc.stdout.strip())

        if failures:
            for f in failures:
                fail(f)
            print(f"test_item318_air_strict_loader: {len(failures)} failure(s)", file=sys.stderr)
            return 1
        if frontend_dylib is not None:
            print("test_item318_air_strict_loader: OK (production strict loader wiring, cold/warm/"
                  "corrupt/missing-dependency/unsupported forbidden-call counters, gateway v2 guards, "
                  "minimal link/dependency audit + real Mesa CPU NIR/ACO text/ISA/ABI parity; "
                  "strictly CPU-only)")
        else:
            print("test_item318_air_strict_loader: OK (production strict loader wiring, cold/warm/"
                  "corrupt/missing-dependency/unsupported forbidden-call counters, gateway v2 guards, "
                  "minimal link/dependency audit; frontend compile skipped: set MESA_DIR/MESA_BUILD "
                  "to the external Mesa build tree to enable it)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
