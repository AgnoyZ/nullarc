#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 303 offline contract: original LLVM-free cold AIR decode boundary.

Verifies the smallest source-backed original C boundary implemented in
src/nmplugin/nvmtl_air_decode.{h,c}:
  - container/wrapper + bitstream record traversal source and hand-authored tests;
  - exact fail-closed unsupported-record rejection (no AIR semantic decode claim);
  - no runtime wiring, no gate/default/cache-namespace change, no legacy fallback change;
  - build.sh / Makefile / offline CI wiring and static symbol audit of the object.

Strictly CPU-only: no GPU/Metal/IOKit/LLVM calls, no live-state read/write.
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

# Exact read-only decoder interface set needed by the independent constants
# module, validated against the actual public decoder header below. Any other
# token (including undeclared names and runtime decoder APIs) is rejected.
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
ALLOWED_MEMORY_UNDEFINED = frozenset({
    "_memcpy", "_memmove", "_memset", "_bzero", "___bzero",
    "___memset_chk", "___memcpy_chk", "___memmove_chk",
})


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    return text


def parse_public_decoder_header(header_text: str) -> dict:
    code = strip_c_comments(header_text)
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
    header_info = parse_public_decoder_header(dec_header_text)
    declared = (header_info["macros"] | header_info["enum_constants"] |
                header_info["typedefs"] | header_info["functions"])
    for name, text in (("nvmtl_air_constants.c", constants_c),
                       ("nvmtl_air_constants.h", constants_h)):
        code = strip_c_comments(text)
        scan = re.sub(r'#\s*include\s*[<"]nvmtl_air_decode\.h[>"]', " ", code)
        for token in sorted(set(DECODER_INTERFACE_RE.findall(scan))):
            if token not in CONSTANTS_READONLY_INTERFACES:
                if token in declared:
                    failures.append(
                        f"constants module must not reference {token}: {name}")
                else:
                    failures.append(
                        f"constants module {name} references undeclared decoder interface: {token}")
            elif token not in declared:
                failures.append(
                    f"constants module {name} references undeclared decoder interface: {token}")
        for m in FILE_IO_CALL_RE.finditer(code):
            fn = m.group(0).split("(", 1)[0].strip()
            failures.append(f"constants module {name} contains forbidden file I/O call: {fn}")
        for m in FILE_IO_INCLUDE_RE.finditer(code):
            failures.append(f"constants module {name} contains forbidden file I/O include: {m.group(0)}")
        if re.search(r"\b(?:FILE|DIR|struct\s+stat)\b", code):
            failures.append(f"constants module {name} references file I/O type")
        for bad in CONSTANTS_FORBIDDEN_TOKENS:
            if bad in code:
                failures.append(f"constants module must not reference {bad}: {name}")
        for label, pat in CONSTANTS_FORBIDDEN_SOURCE_PATTERNS:
            if re.search(pat, code):
                failures.append(f"constants module {name} contains forbidden {label}")
        for needle in CONSTANTS_FORBIDDEN_NEEDLES:
            if needle in text:
                failures.append(f"constants module {name} contains forbidden string {needle!r}")
    return failures


CONSTANTS_SOURCE_PATHS = frozenset({
    "src/nmplugin/nvmtl_air_constants.c",
    "src/nmplugin/nvmtl_air_constants.h",
})

def air_metadata_module_source_failures(dec_header_text: str, air_c: str,
                                        air_h: str) -> list[str]:
    failures: list[str] = []
    header_info = parse_public_decoder_header(dec_header_text)
    declared = (header_info["macros"] | header_info["enum_constants"] |
                header_info["typedefs"] | header_info["functions"])
    for name, text in (("air_metadata.c", air_c), ("air_metadata.h", air_h)):
        code = strip_c_comments(text)
        scan = re.sub(r'#\s*include\s*[<"]nvmtl_air_decode\.h[>"]', " ", code)
        for token in sorted(set(DECODER_INTERFACE_RE.findall(scan))):
            if token not in AIR_METADATA_READONLY_INTERFACES:
                if token in declared:
                    failures.append(
                        f"air_metadata module must not reference {token}: {name}")
                else:
                    failures.append(
                        f"air_metadata module {name} references undeclared decoder interface: {token}")
            elif token not in declared:
                failures.append(
                    f"air_metadata module {name} references undeclared decoder interface: {token}")
        for m in FILE_IO_CALL_RE.finditer(code):
            fn = m.group(0).split("(", 1)[0].strip()
            failures.append(f"air_metadata module {name} contains forbidden file I/O call: {fn}")
        for m in FILE_IO_INCLUDE_RE.finditer(code):
            failures.append(
                f"air_metadata module {name} contains forbidden file I/O include: {m.group(0)}")
        if re.search(r"\b(?:FILE|DIR|struct\s+stat)\b", code):
            failures.append(f"air_metadata module {name} references file I/O type")
        for bad in AIR_METADATA_FORBIDDEN_TOKENS:
            if bad in code:
                failures.append(f"air_metadata module must not reference {bad}: {name}")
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
        code = strip_c_comments(text)
        scan = re.sub(r'#\s*include\s*[<"]nvmtl_air_decode\.h[>"]', " ", code)
        for token in sorted(set(DECODER_INTERFACE_RE.findall(scan))):
            if token not in FUNCTION_BODY_READONLY_INTERFACES:
                if token in declared:
                    failures.append(
                        f"function_body module must not reference {token}: {name}")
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
                failures.append(f"function_body module must not reference {bad}: {name}")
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
        # Wiring checks run before any allowed-module special branch.
        if rel not in CONSTANTS_SOURCE_PATHS and "nvmtl_air_constants" in text:
            failures.append(
                f"constants module must stay unwired; production file references it: {p.name}")
        if rel not in AIR_METADATA_SOURCE_PATHS and air_metadata_reference(text):
            failures.append(
                f"air_metadata module must stay unwired; production file references it: {p.name}")
        if rel not in FUNCTION_BODY_SOURCE_PATHS and function_body_reference(text):
            failures.append(
                f"function_body module must stay unwired; production file references it: {p.name}")
    return failures


def audit_constants_object(root: pathlib.Path, failures: list[str]) -> None:
    cc = os.environ.get("CC", "cc")
    with tempfile.TemporaryDirectory(prefix="item303-constants-obj-") as td:
        obj = pathlib.Path(td) / "nvmtl_air_constants.o"
        proc = subprocess.run(
            [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
             "-I", str(root / "src" / "nmplugin"), "-c",
             str(root / "src" / "nmplugin" / "nvmtl_air_constants.c"),
             "-o", str(obj)],
            cwd=str(root), text=True, capture_output=True, timeout=120)
        if proc.returncode != 0:
            failures.append(f"constants module object compile failed: {proc.stderr.strip()[:300]}")
            return
        nm = shutil.which("nm") or "/usr/bin/nm"
        pu = subprocess.run([nm, "-u", str(obj)], text=True, capture_output=True, timeout=30)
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
        pg = subprocess.run([nm, "-g", str(obj)], text=True, capture_output=True, timeout=30)
        if pg.returncode != 0:
            failures.append("constants module nm -g failed")
        else:
            exports = set(re.findall(r"(?m)^[0-9A-Fa-f]+\s+[TDSB]\s+(\S+)\s*$", pg.stdout))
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
            failures.append(f"constants fixture {label!r} missing expected failure {needle!r}; got={got}")
    with tempfile.TemporaryDirectory(prefix="item303-constants-wiring-") as td:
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
            if not any(name in msg and "production file references it" in msg for msg in got):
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
    with tempfile.TemporaryDirectory(prefix="item303-air-metadata-wiring-") as td:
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
            if not any(name in msg and
                       "air_metadata module must stay unwired; production file references it" in msg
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
    with tempfile.TemporaryDirectory(prefix="item303-function-body-wiring-") as td:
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
                       "function_body module must stay unwired; production file references it" in msg
                       for msg in got):
                failures.append(f"function_body wiring fixture {name} not rejected; got={got}")
            path.unlink()


def main() -> int:
    failures: list[str] = []

    def fail(msg: str) -> None:
        failures.append(msg)

    dec_h = read("src/nmplugin/nvmtl_air_decode.h")
    dec_c = read("src/nmplugin/nvmtl_air_decode.c")
    constants_c = read("src/nmplugin/nvmtl_air_constants.c")
    constants_h = read("src/nmplugin/nvmtl_air_constants.h")
    air_c = read("src/nmplugin/air_metadata.c")
    air_h = read("src/nmplugin/air_metadata.h")
    fb_c = read("src/nmplugin/nvmtl_air_function_body.c")
    fb_h = read("src/nmplugin/nvmtl_air_function_body.h")
    failures.extend(constants_module_source_failures(dec_h, constants_c, constants_h))
    failures.extend(air_metadata_module_source_failures(dec_h, air_c, air_h))
    failures.extend(function_body_module_source_failures(dec_h, fb_c, fb_h))
    failures.extend(scan_constants_production_wiring(ROOT))
    audit_constants_object(ROOT, failures)
    audit_constants_fixtures(failures)
    audit_air_metadata_fixtures(failures)
    audit_function_body_fixtures(failures)
    test_c = read("tests/test_air_decode_bitstream.c")
    doc = read("docs/item303-llvm-free-air-decode.md")
    build_sh = read("src/nmplugin/build.sh")
    makefile = read("Makefile")
    ci = read("tools/nullarc_offline_ci.py")
    audit_tool = read("tools/audit_native_g2_dependencies.py")
    library_load = read("src/nmplugin/NVMTLLibraryLoad.m")
    cache_ver = read("src/nmplugin/nvmtl_cache_version.h")
    cache_rec = read("src/nmplugin/nvmtl_cache_rec.h")
    app_profile = read("src/nmplugin/nvmtl_app_profile.h")

    # --- Original boundary contract tokens ---
    for tok in (
        "#define NVMTL_AIR_DECODE_CONTRACT_VERSION 1u",
        "#define NVMTL_AIR_DECODE_MAX_INPUT_BYTES",
        "0xDEC04342u",
        "0x0B17C0DEu",
        "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD = -17",
        "NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH",
        "NVMTL_AIR_DECODE_ERR_OVERSIZE",
        "nvmtl_air_decode_scan(const uint8_t *air, size_t air_size,",
        "nvmtl_air_decode_status_str(int status)",
        "Supported AIR semantic records: none yet",
    ):
        if tok not in dec_h:
            fail(f"decoder header missing token: {tok!r}")
    for tok in (
        "nv_rd_bits",
        "nv_rd_vbr",
        "nv_rd_align32",
        "nv_parse_abbrev",
        "nv_decode_abbrev_record",
        "nv_decode_unabbrev_record",
        "nv_scan_block",
        "NV_ABBREV_ENTER_SUBBLOCK",
        "NV_ENC_ARRAY",
        "NV_ENC_BLOB",
        "NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID",
        "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD",
        "nv_set_err",
    ):
        if tok not in dec_c:
            fail(f"decoder source missing token: {tok!r}")

    # --- No LLVM/Vulkan/IOKit/dlopen/env/I/O in the decoder sources ---
    for name, text in (("nvmtl_air_decode.h", dec_h), ("nvmtl_air_decode.c", dec_c)):
        for bad, pat in (
            ("dlopen call", r"\bdlopen\s*\("),
            ("dlsym call", r"\bdlsym\s*\("),
            ("posix_spawn call", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
            ("popen/system call", r"\b(?:popen|system)\s*\("),
            ("getenv call", r"\bgetenv\s*\("),
            ("setenv call", r"\bsetenv\s*\("),
            ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
            ("nvmtl_vk call", r"\bnvmtl_vk_[A-Za-z0-9_]*\s*\("),
            ("vk call", r"\bvk[A-Z][A-Za-z0-9_]*\s*\("),
            ("LLVM include", r'#\s*include\s*[<"]llvm'),
            ("Vulkan include", r'#\s*include\s*[<"]vulkan'),
            ("IOKit include", r'#\s*include\s*[<"]IOKit'),
            ("dlfcn include", r'#\s*include\s*[<"]dlfcn\.h'),
            ("spawn include", r'#\s*include\s*[<"]spawn\.h'),
        ):
            if re.search(pat, text):
                fail(f"{name} must not contain {bad}")
        for needle in ("libLLVM", "air-opt", "libvulkan", "libnvmtl_translate"):
            if needle in text:
                fail(f"{name} must not contain forbidden string {needle!r}")

    # --- No runtime wiring; gate remains unwired; legacy path untouched ---
    for p in sorted((ROOT / "src" / "nmplugin").iterdir()):
        if p.suffix not in (".c", ".h", ".m", ".mm"):
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        # Wiring checks run before allowed-module/decoder special branches.
        if p.name not in ("nvmtl_air_constants.c", "nvmtl_air_constants.h") and "nvmtl_air_constants" in text:
            fail(f"constants module must stay unwired; production file references it: {p.name}")
        if p.name not in ("air_metadata.c", "air_metadata.h") and air_metadata_reference(text):
            fail(f"air_metadata module must stay unwired; production file references it: {p.name}")
        if (p.name not in ("nvmtl_air_function_body.c", "nvmtl_air_function_body.h")
                and function_body_reference(text)):
            fail(f"function_body module must stay unwired; production file references it: {p.name}")
        if p.name in ("nvmtl_air_decode.c", "nvmtl_air_decode.h",
                      "nvmtl_air_gateway.c", "nvmtl_air_gateway.h",
                      "nvmtl_air_loader_strict.c", "nvmtl_air_loader_strict.h",
                      "nvmtl_air_strict_compile.c", "nvmtl_air_strict_compile.h"):
            continue
        if p.name in ("nvmtl_air_constants.c", "nvmtl_air_constants.h",
                      "air_metadata.c", "air_metadata.h",
                      "nvmtl_air_function_body.c", "nvmtl_air_function_body.h"):
            continue
        if "nvmtl_air_decode" in text:
            fail(f"decoder must stay unwired; production file references it: {p.name}")
        if p.name != "nvmtl_g2_standalone_gate.h":
            if "NVMTL_RENDER_G2_STANDALONE" in text or "nvmtl_g2_standalone_parse_gate" in text:
                fail(f"standalone gate must remain unwired; production file references it: {p.name}")
    if "nvmtl_air_decode" in library_load:
        fail("NVMTLLibraryLoad.m must not call the new decoder")
    strict_c = read("src/nmplugin/nvmtl_air_loader_strict.c")
    strict_h = read("src/nmplugin/nvmtl_air_loader_strict.h")
    if "nvmtl_air_decode" in strict_c or "nvmtl_air_decode" in strict_h:
        fail("strict loader must not call the new decoder directly")
    if ("nvmtl_air_decode" in read("src/nmplugin/nvmtl_air_strict_compile.c") or
            "nvmtl_air_decode" in read("src/nmplugin/nvmtl_air_strict_compile.h")):
        fail("strict compile adapter must not call the new decoder directly")
    if "nullarc_air_gateway_bytes_to_text_auto(" not in strict_c:
        fail("strict loader must route through the gateway auto entry")
    for anchor in ("air-runtime/libLLVM.dylib", "LLVMParseBitcodeInContext2", "NVMTL_AIR_OPT"):
        if anchor not in library_load:
            fail(f"legacy cold-decode anchor missing from NVMTLLibraryLoad.m: {anchor!r}")

    # --- Cache namespace/version implications frozen ---
    if '#define NVMTL_CACHE_CONTRACT_VERSION "a1"' not in cache_ver:
        fail("NVMTL_CACHE_CONTRACT_VERSION must remain a1 (no cache bump without wiring)")
    if "NVMTL_CACHE_KIND_AIR_TEXT = 3" not in cache_rec:
        fail("NVMTL_CACHE_KIND_AIR_TEXT must remain kind 3")
    if 'nvmtl_profile_air_leaf' not in app_profile or '"%s.%s.%s.cll"' not in app_profile:
        fail("AIR text cache leaf format changed")
    if "nvmtl_cache_load_record(cache, NVMTL_CACHE_KIND_AIR_TEXT, NVMTL_AIR_TEXT_MAX_BYTES, NO)" not in library_load:
        fail("legacy AIR text cache lookup changed")
    if "nvmtl_cache_" in dec_c:
        fail("decoder must not touch cache records yet; a future standalone namespace is required")

    # --- Build wiring / recipe ---
    for tok in ("nvmtl_air_decode", '"$OUT/nvmtl_air_decode.o"'):
        if tok not in build_sh:
            fail(f"src/nmplugin/build.sh missing decoder wiring: {tok!r}")
    if re.search(r"(?:^|\s)-lLLVM\b", build_sh) or re.search(r"(?:^|\s)-lvulkan", build_sh):
        fail("build.sh must not link LLVM or Vulkan directly")
    for tok in (
        "$(TEST_BIN_DIR)/nvmtl_air_decode.o",
        "$(TEST_BIN_DIR)/test_air_decode_bitstream",
        "python3 -B tests/test_item303_air_decode_boundary.py",
        "test-item303-air-decode-bitstream",
    ):
        if tok not in makefile:
            fail(f"Makefile missing Item 303 wiring token: {tok!r}")
    if "test-item303-air-decode-bitstream" not in makefile.split("check-wave18c:", 1)[1].split("\n", 1)[0]:
        fail("check-wave18c does not include test-item303-air-decode-bitstream")
    if "item303-air-decode-bitstream" not in ci:
        fail("offline CI catalog missing item303 suite")
    if "nvmtl_air_decode.c" not in audit_tool or "nvmtl_air_decode.h" not in audit_tool:
        fail("dependency audit tool does not include decoder sources")
    for tok in (
        "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD",
        "NVMTL_AIR_DECODE_ERR_TRUNCATED",
        "NVMTL_AIR_DECODE_ERR_OVERSIZE",
        "NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH",
        "NVMTL_AIR_DECODE_ERR_BAD_ABBREV",
        "test_blockinfo_abbrev_operands",
        "test_unsupported_records",
        "bw_begin_block",
    ):
        if tok not in test_c:
            fail(f"hand-authored fixture test missing token: {tok!r}")
    for tok in ("supported", "cache", "a1", "not wired", "semantic"):
        if tok.lower() not in doc.lower():
            fail(f"Item 303 record missing documentation token: {tok!r}")

    # --- Static symbol audit of the compiled production object ---
    obj = ROOT / "build" / "tests" / "nvmtl_air_decode.o"
    if not obj.is_file():
        fail(f"missing decoder object for symbol audit: {obj} (run make test-item303-air-decode-bitstream)")
    else:
        nm = shutil.which("nm") or "/usr/bin/nm"
        for args, label in ((["-g", str(obj)], "nm -g"), (["-u", str(obj)], "nm -u")):
            proc = subprocess.run([nm] + args, capture_output=True, text=True, cwd=ROOT, timeout=30)
            if proc.returncode != 0:
                fail(f"{label} failed on decoder object: {proc.stderr.strip()}")
                continue
            text = proc.stdout
            for sym in re.findall(r"(?m)^\s*(?:U\s+)?(?:[0-9A-Fa-f]+\s+[A-Za-z]\s+)?(_[A-Za-z0-9_$.@]+)\s*$", text):
                if re.search(r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|nvmtl_translate|xlate_|dlopen|dlsym|posix_spawn|air-opt", sym):
                    fail(f"{label}: forbidden symbol in decoder object: {sym}")
            if label == "nm -g":
                if "_nvmtl_air_decode_scan" not in text or "_nvmtl_air_decode_status_str" not in text:
                    fail("decoder object missing expected exported symbols")
                defined = re.findall(r"(?m)^[0-9A-Fa-f]+\s+[TDSB]\s+(\S+)\s*$", text)
                for sym in defined:
                    if not sym.startswith("_nvmtl_air_decode_"):
                        fail(f"unexpected global symbol in decoder object: {sym}")

    if failures:
        for msg in failures:
            print(f"FAIL: {msg}", file=sys.stderr)
        print(f"test_item303_air_decode_boundary: {len(failures)} violation(s)", file=sys.stderr)
        return 1
    print("test_item303_air_decode_boundary: OK (original C boundary, fail-closed records, gate unwired, cache a1 frozen, static symbol audit clean; strictly offline)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
