#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 319 offline runner: original-C AIR compute buffer read/add/write subset.

Always (hermetic, no Mesa): builds tests/test_item319_air_buffer_ops.c under
ASan/UBSan together with the original decoder and runs hand-authored bitcode
fixtures through:

  bytes -> nvmtl_air_decode_semantic_ex(BUFFER_OPS) -> nvmtl_air_decode_to_text
        -> decoded semantic assertions, independent tiny evaluator, negative
           metadata/instruction/flag cases.

When MESA_DIR/MESA_BUILD point at an external built Mesa tree (or MESA_BUILD
is unset and MESA_DIR/build plus MESA_DIR/build-dbg exist): also builds the
real libnullarc_air_nir.dylib with tools/stage3_air_nir_poc/build_dylib.sh for
the release and/or debug build, links this harness to the dylib, compiles both
the decoder text and independent golden text through the actual AIR front end
-> NIR validation -> ACO Wave32 path, compares ISA/ABI parity, asserts distinct
observable ISA outputs and compares release/debug evidence lines.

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
TEST_C = ROOT / "tests" / "test_item319_air_buffer_ops.c"
DECODER_C = ROOT / "src" / "nmplugin" / "nvmtl_air_decode.c"
DECODER_H = ROOT / "src" / "nmplugin" / "nvmtl_air_decode.h"
BUILD_DYLIB = ROOT / "tools" / "stage3_air_nir_poc" / "build_dylib.sh"
DOC = ROOT / "docs" / "item319-air-buffer-ops.md"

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
CONSTANTS_FORBIDDEN_DECODER_CALLS = (
    "nvmtl_air_decode_semantic",
    "nvmtl_air_decode_semantic_ex",
    "nvmtl_air_decode_to_text",
    "nvmtl_air_decode_scan",
    "nvmtl_air_decode_status_str",
)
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
AIR_METADATA_FORBIDDEN_DECODER_CALLS = (
    "nvmtl_air_decode_semantic",
    "nvmtl_air_decode_semantic_ex",
    "nvmtl_air_decode_to_text",
    "nvmtl_air_decode_scan",
    "nvmtl_air_decode_status_str",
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

# Scoped consumer contract: the gateway may reference only decoder interfaces
# that are actually declared/defined in the public decoder header. Every token
# is validated against nvmtl_air_decode.h (macro, enum, typedef or public
# function); public function prototypes are compared with the decoder source
# definitions and compiled-object exports so a missing or drifted interface
# fails closed instead of relying on a stale hand-maintained allowlist.
HEADER_INTERFACE_BASENAME = "nvmtl_air_decode"

DECODER_INTERFACE_RE = re.compile(
    r"\b(?:nvmtl_air_decode[A-Za-z0-9_]*|nvmtl_air_sem[A-Za-z0-9_]*|"
    r"NVMTL_AIR_DECODE[A-Za-z0-9_]*|NVMTL_AIR_SEM[A-Za-z0-9_]*)\b"
)

FORBIDDEN_CALL_RES = (
    ("dlopen call", r"\bdlopen\s*\("),
    ("dlsym call", r"\bdlsym\s*\("),
    ("posix_spawn call", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
    ("popen/system call", r"\b(?:popen|system)\s*\("),
    ("getenv call", r"\bgetenv\s*\("),
    ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
    ("vk call", r"\bvk[A-Z][A-Za-z0-9_]*\s*\("),
)
FORBIDDEN_DECODER_NEEDLES = (
    "libLLVM", "air-opt", "libvulkan", "libnvmtl_translate", "nvmtl_cache_",
)

FORBIDDEN_DYLIB_DEPS = (
    "libLLVM", "libvulkan", "libnvmtl_translate", "vulkan", "Vulkan",
    "radeon", "Radeon", "turnip", "Turnip", "Metal", "IOKit", "LLVM",
)
FORBIDDEN_IMPORT_RE = re.compile(
    r"^(?:_?)(?:dlopen|dlsym|posix_spawn[A-Za-z0-9_]*|popen|system|execve|execl|execv|fork|"
    r"vfork|LLVM[A-Za-z0-9_]*|vk[A-Z][A-Za-z0-9_]*|xlate_[A-Za-z0-9_]*)$"
)
EXPECTED_DYLIB_EXPORTS = {
    "_nullarc_air_nir_abi_version",
    "_nullarc_air_nir_compile",
    "_nullarc_air_nir_result_free",
    "_nullarc_air_nir_graphics_abi_version",
    "_nullarc_air_nir_compile_graphics",
    "_nullarc_air_nir_free_graphics_result",
}

EXPECTED_FIXTURES = (
    "item319_add_one",
    "item319_add_seven",
    "item319_add_two_buffers",
    "item319_add_flagged",
    "item319_add_at0",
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


def fail(msg: str) -> None:
    print(f"test_item319_air_buffer_ops: FAIL: {msg}", file=sys.stderr)


_C_TYPE_WORDS = frozenset({
    "void", "const", "volatile", "restrict", "signed", "unsigned",
    "char", "short", "int", "long", "float", "double", "bool",
})


def strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    return text


def _normalize_type_text(text: str) -> str:
    norm = re.sub(r"\s+", " ", text.strip())
    norm = re.sub(r"\s*\*\s*", " * ", norm)
    norm = re.sub(r"\s+", " ", norm).strip()
    parts = norm.split(" ")
    if (len(parts) > 1 and re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", parts[-1])
            and parts[-1] not in _C_TYPE_WORDS):
        # Drop the parameter/variable name; compare C types only.
        parts.pop()
    return " ".join(parts)


def _normalize_signature(ret_type: str, name: str, params_text: str) -> str:
    params = []
    for raw in params_text.split(","):
        raw = raw.strip()
        if not raw or raw == "void":
            continue
        params.append(_normalize_type_text(raw))
    return f"{_normalize_type_text(ret_type)} {name}({', '.join(params)})"


_FUNC_HEAD_RE = re.compile(
    r"(?ms)^[ \t]*((?:const\s+)?[A-Za-z_][A-Za-z0-9_]*[ \t\*]*?)"
    r"\b(nvmtl_air_decode_[A-Za-z0-9_]*)\s*\(([^;{}]*?)\)\s*([;{])"
)


def parse_public_decoder_header(header_text: str) -> dict:
    code = strip_c_comments(header_text)
    macros = set()
    for match in re.finditer(
            r"(?m)^[ \t]*#[ \t]*define[ \t]+([A-Za-z_][A-Za-z0-9_]*)", code):
        macros.add(match.group(1))
    typedefs = set()
    for match in re.finditer(
            r"typedef\s+(?:struct|enum|union)\b[^;{]*\{.*?\}\s*"
            r"([A-Za-z_][A-Za-z0-9_]*)\s*;", code, re.S):
        typedefs.add(match.group(1))
    for match in re.finditer(
            r"typedef\s+(?!struct\b|enum\b|union\b)([^;]+?)\s+"
            r"([A-Za-z_][A-Za-z0-9_]*)\s*;", code):
        typedefs.add(match.group(2))
    enum_constants = set()
    for match in re.finditer(
            r"typedef\s+enum\s*\{(.*?)\}\s*[A-Za-z_][A-Za-z0-9_]*\s*;",
            code, re.S):
        for item in match.group(1).split(","):
            entry = re.match(r"\s*([A-Za-z_][A-Za-z0-9_]*)", item)
            if entry:
                enum_constants.add(entry.group(1))
    functions = {}
    for match in _FUNC_HEAD_RE.finditer(code):
        if match.group(4) != ";":
            continue
        functions[match.group(2)] = _normalize_signature(
            match.group(1), match.group(2), match.group(3))
    return {
        "macros": macros,
        "enum_constants": enum_constants,
        "typedefs": typedefs,
        "functions": functions,
    }


def parse_decoder_function_definitions(decoder_text: str) -> dict:
    code = strip_c_comments(decoder_text)
    definitions = {}
    for match in _FUNC_HEAD_RE.finditer(code):
        if match.group(4) != "{":
            continue
        definitions[match.group(2)] = _normalize_signature(
            match.group(1), match.group(2), match.group(3))
    return definitions


def audit_decoder_interface_contract(decoder_header: str, decoder_source: str,
                                     header_info: dict | None = None) -> list[str]:
    failures: list[str] = []
    if header_info is None:
        header_info = parse_public_decoder_header(decoder_header)
    definitions = parse_decoder_function_definitions(decoder_source)
    if not header_info["functions"]:
        failures.append("decoder header declares no public nvmtl_air_decode_* functions")
    for name, signature in sorted(header_info["functions"].items()):
        if name not in definitions:
            failures.append(
                f"public decoder interface missing implementation: {name}"
            )
        elif definitions[name] != signature:
            failures.append(
                f"public decoder interface signature drift: {name} "
                f"header={signature!r} source={definitions[name]!r}"
            )
    for name in sorted(set(definitions) - set(header_info["functions"])):
        failures.append(
            f"decoder source defines undeclared public function: {name}"
        )
    return failures


def _gateway_interface_error(token: str, header_info: dict) -> str | None:
    if token == HEADER_INTERFACE_BASENAME:
        # Header basename in `#include "nvmtl_air_decode.h"` / comments.
        return None
    if (token in header_info["functions"] or token in header_info["typedefs"]
            or token in header_info["macros"]
            or token in header_info["enum_constants"]):
        return None
    return (f"references undefined decoder interface: {token} "
            "(not declared in nvmtl_air_decode.h)")


def constants_module_source_failures(header_info: dict, rel: str,
                                     text: str) -> list[str]:
    failures: list[str] = []
    code = strip_c_comments(text)
    scan = re.sub(r'#\s*include\s*[<"]nvmtl_air_decode\.h[>"]', " ", code)
    runtime_tokens = set(CONSTANTS_FORBIDDEN_DECODER_CALLS)
    for token in sorted(set(DECODER_INTERFACE_RE.findall(scan))):
        error = _gateway_interface_error(token, header_info)
        if error:
            if token not in runtime_tokens:
                failures.append(f"constants module {rel} {error}")
        elif token not in CONSTANTS_READONLY_INTERFACES:
            if token not in runtime_tokens:
                failures.append(
                    f"constants module {rel} references unsupported decoder interface: {token}")
    for call in CONSTANTS_FORBIDDEN_DECODER_CALLS:
        if call in text:
            failures.append(
                f"constants module {rel} must not call decoder runtime interface: {call}")
    for token in ("NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
                  "NVMTL_AIR_SEM_INST_GEP", "NVMTL_AIR_SEM_INST_STORE",
                  "NVMTL_AIR_SEM_ARG_KIND_BUFFER"):
        if token in text:
            failures.append(
                f"Item 319 opt-in interface must stay unused in constants module {rel}: {token}")
    for m in FILE_IO_CALL_RE.finditer(code):
        fn = m.group(0).split("(", 1)[0].strip()
        failures.append(
            f"constants module {rel} contains forbidden file I/O call: {fn}")
    for m in FILE_IO_INCLUDE_RE.finditer(code):
        failures.append(
            f"constants module {rel} contains forbidden file I/O include: {m.group(0)}")
    if re.search(r"\b(?:FILE|DIR|struct\s+stat)\b", code):
        failures.append(f"constants module {rel} references file I/O type")
    for bad in CONSTANTS_FORBIDDEN_TOKENS:
        if bad in code:
            failures.append(f"constants module {rel} must not reference {bad}")
    for label, pat in CONSTANTS_FORBIDDEN_SOURCE_PATTERNS:
        if re.search(pat, code):
            failures.append(f"constants module {rel} contains forbidden {label}")
    for needle in CONSTANTS_FORBIDDEN_NEEDLES:
        if needle in text:
            failures.append(
                f"constants module {rel} contains forbidden string {needle!r}")
    return failures


def air_metadata_module_source_failures(header_info: dict, rel: str,
                                        text: str) -> list[str]:
    failures: list[str] = []
    code = strip_c_comments(text)
    scan = re.sub(r'#\s*include\s*[<"]nvmtl_air_decode\.h[>"]', " ", code)
    runtime_tokens = set(AIR_METADATA_FORBIDDEN_DECODER_CALLS)
    for token in sorted(set(DECODER_INTERFACE_RE.findall(scan))):
        error = _gateway_interface_error(token, header_info)
        if error:
            if token not in runtime_tokens:
                failures.append(f"air_metadata module {rel} {error}")
        elif token not in AIR_METADATA_READONLY_INTERFACES:
            if token not in runtime_tokens:
                failures.append(
                    f"air_metadata module {rel} references unsupported decoder interface: {token}")
    for call in AIR_METADATA_FORBIDDEN_DECODER_CALLS:
        if call in text:
            failures.append(
                f"air_metadata module {rel} must not call decoder runtime interface: {call}")
    for token in ("NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
                  "NVMTL_AIR_SEM_INST_GEP", "NVMTL_AIR_SEM_INST_STORE",
                  "NVMTL_AIR_SEM_ARG_KIND_BUFFER"):
        if token in text:
            failures.append(
                f"Item 319 opt-in interface must stay unused in air_metadata module {rel}: {token}")
    for m in FILE_IO_CALL_RE.finditer(code):
        fn = m.group(0).split("(", 1)[0].strip()
        failures.append(
            f"air_metadata module {rel} contains forbidden file I/O call: {fn}")
    for m in FILE_IO_INCLUDE_RE.finditer(code):
        failures.append(
            f"air_metadata module {rel} contains forbidden file I/O include: {m.group(0)}")
    if re.search(r"\b(?:FILE|DIR|struct\s+stat)\b", code):
        failures.append(f"air_metadata module {rel} references file I/O type")
    for bad in AIR_METADATA_FORBIDDEN_TOKENS:
        if bad in code:
            failures.append(f"air_metadata module {rel} must not reference {bad}")
    for label, pat in CONSTANTS_FORBIDDEN_SOURCE_PATTERNS:
        if re.search(pat, code):
            failures.append(f"air_metadata module {rel} contains forbidden {label}")
    for needle in AIR_METADATA_FORBIDDEN_NEEDLES:
        if needle in text:
            failures.append(
                f"air_metadata module {rel} contains forbidden string {needle!r}")
    return failures


def function_body_module_source_failures(header_info: dict, rel: str,
                                         text: str) -> list[str]:
    failures: list[str] = []
    code = strip_c_comments(text)
    scan = re.sub(r'#\s*include\s*[<"]nvmtl_air_decode\.h[>"]', " ", code)
    runtime_tokens = set(AIR_METADATA_FORBIDDEN_DECODER_CALLS)
    for token in sorted(set(DECODER_INTERFACE_RE.findall(scan))):
        error = _gateway_interface_error(token, header_info)
        if error:
            if token not in runtime_tokens:
                failures.append(f"function_body module {rel} {error}")
        elif token not in FUNCTION_BODY_READONLY_INTERFACES:
            if token not in runtime_tokens:
                failures.append(
                    f"function_body module {rel} references unsupported decoder interface: {token}")
    for call in AIR_METADATA_FORBIDDEN_DECODER_CALLS:
        if call in text:
            failures.append(
                f"function_body module {rel} must not call decoder runtime interface: {call}")
    for token in ("NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
                  "NVMTL_AIR_SEM_INST_GEP", "NVMTL_AIR_SEM_INST_STORE",
                  "NVMTL_AIR_SEM_ARG_KIND_BUFFER"):
        if token in text:
            failures.append(
                f"Item 319 opt-in interface must stay unused in function_body module {rel}: {token}")
    for m in FILE_IO_CALL_RE.finditer(code):
        fn = m.group(0).split("(", 1)[0].strip()
        failures.append(
            f"function_body module {rel} contains forbidden file I/O call: {fn}")
    for m in FILE_IO_INCLUDE_RE.finditer(code):
        failures.append(
            f"function_body module {rel} contains forbidden file I/O include: {m.group(0)}")
    if re.search(r"\b(?:FILE|DIR|struct\s+stat)\b", code):
        failures.append(f"function_body module {rel} references file I/O type")
    for bad in FUNCTION_BODY_FORBIDDEN_TOKENS:
        if bad in code:
            failures.append(f"function_body module {rel} must not reference {bad}")
    for label, pat in CONSTANTS_FORBIDDEN_SOURCE_PATTERNS:
        if re.search(pat, code):
            failures.append(f"function_body module {rel} contains forbidden {label}")
    for needle in FUNCTION_BODY_FORBIDDEN_NEEDLES:
        if needle in text:
            failures.append(
                f"function_body module {rel} contains forbidden string {needle!r}")
    return failures


def audit_constants_object(root: pathlib.Path, failures: list[str]) -> None:
    cc = os.environ.get("CC", "cc")
    with tempfile.TemporaryDirectory(prefix="item319-constants-obj-") as td:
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


def audit_constants_module_fixtures(failures: list[str]) -> None:
    dec_h = read("src/nmplugin/nvmtl_air_decode.h")
    fixture_c = (
        '#include "nvmtl_air_constants.h"\n'
        'int nv_fixture(const nvmtl_air_sem_type_t *t, nvmtl_air_decode_error_t *e) {\n'
        '    if (!t || !e) return NVMTL_AIR_DECODE_ERR_ARG;\n'
        '    return NVMTL_AIR_DECODE_OK;\n'
        '}\n')
    fixture_h = ('#include "nvmtl_air_decode.h"\n'
                 '#define NV_FIXTURE_MAX NVMTL_AIR_SEM_MAX_TYPES\n')
    header_info = parse_public_decoder_header(dec_h)
    if (constants_module_source_failures(header_info, "nvmtl_air_constants.c", fixture_c) or
            constants_module_source_failures(header_info, "nvmtl_air_constants.h", fixture_h)):
        failures.append("constants read-only positive fixture failed")
    cases = (
        ("undeclared decoder interface",
         "nvmtl_air_constants.c",
         fixture_c + "\n#if 0\nextern int nvmtl_air_decode_undeclared_probe(void);\n#endif\n",
         "undefined decoder interface: nvmtl_air_decode_undeclared_probe"),
        ("header undeclared decoder interface", "nvmtl_air_constants.h",
         fixture_h + "\nextern int nvmtl_air_decode_undeclared_hdr_probe(void);\n",
         "undefined decoder interface: nvmtl_air_decode_undeclared_hdr_probe"),
        ("unexecuted branch file I/O", "nvmtl_air_constants.c",
         fixture_c + '\nstatic void dead_io(void) { if (0) { extern long write(int, const void *, unsigned long); (void)write(1, "", 0); } }\n',
         "forbidden file I/O call: write"),
        ("header file I/O", "nvmtl_air_constants.h",
         fixture_h + "\n#include <stdio.h>\n", "forbidden file I/O include"),
    )
    for label, rel, text, needle in cases:
        got = constants_module_source_failures(header_info, rel, text)
        if not any(needle in msg for msg in got):
            failures.append(
                f"constants fixture {label!r} missing expected failure {needle!r}; got={got}")
    with tempfile.TemporaryDirectory(prefix="item319-constants-wiring-") as td:
        root = pathlib.Path(td)
        plugin = root / "src" / "nmplugin"
        plugin.mkdir(parents=True)
        (plugin / "nvmtl_air_decode.h").write_text(dec_h, encoding="utf-8")
        (plugin / "nvmtl_air_constants.c").write_text(fixture_c, encoding="utf-8")
        (plugin / "nvmtl_air_constants.h").write_text(fixture_h, encoding="utf-8")
        if scan_production_sources(root, header_info):
            failures.append("constants wiring positive fixture failed")
        for name in ("NVMTLLibraryLoad.m", "nvmtl_air_gateway.c",
                     "nvmtl_air_loader_strict.c"):
            path = plugin / name
            path.write_text("/* negative fixture */ nvmtl_air_constants_init\n", encoding="utf-8")
            got = scan_production_sources(root, header_info)
            if not any(name in msg and "production file references it" in msg for msg in got):
                failures.append(f"wiring fixture {name} not rejected; got={got}")
            path.unlink()


def audit_air_metadata_module_fixtures(failures: list[str]) -> None:
    dec_h = read("src/nmplugin/nvmtl_air_decode.h")
    fixture_c = (
        '#include "air_metadata.h"\n'
        'int nv_fixture(const nvmtl_air_sem_md_t *md, nvmtl_air_decode_error_t *e) {\n'
        '    if (!md || !e) return NVMTL_AIR_DECODE_ERR_ARG;\n'
        '    return NVMTL_AIR_DECODE_OK;\n'
        '}\n')
    fixture_h = ('#include "nvmtl_air_decode.h"\n'
                 '#define NV_FIXTURE_MAX NVMTL_AIR_SEM_MAX_STRING\n')
    header_info = parse_public_decoder_header(dec_h)
    if (air_metadata_module_source_failures(header_info, "air_metadata.c", fixture_c) or
            air_metadata_module_source_failures(header_info, "air_metadata.h", fixture_h)):
        failures.append("air_metadata read-only positive fixture failed")
    cases = (
        ("undeclared decoder interface", "air_metadata.c",
         fixture_c + "\n#if 0\nextern int nvmtl_air_decode_undeclared_probe(void);\n#endif\n",
         "undefined decoder interface: nvmtl_air_decode_undeclared_probe"),
        ("header undeclared decoder interface", "air_metadata.h",
         fixture_h + "\nextern int nvmtl_air_decode_undeclared_hdr_probe(void);\n",
         "undefined decoder interface: nvmtl_air_decode_undeclared_hdr_probe"),
        ("unexecuted branch file I/O", "air_metadata.c",
         fixture_c + '\nstatic void dead_io(void) { if (0) { extern long write(int, const void *, unsigned long); (void)write(1, "", 0); } }\n',
         "forbidden file I/O call: write"),
        ("header file I/O", "air_metadata.h",
         fixture_h + "\n#include <stdio.h>\n", "forbidden file I/O include"),
    )
    for label, rel, text, needle in cases:
        got = air_metadata_module_source_failures(header_info, rel, text)
        if not any(needle in msg for msg in got):
            failures.append(
                f"air_metadata fixture {label!r} missing expected failure {needle!r}; got={got}")
    with tempfile.TemporaryDirectory(prefix="item319-air-metadata-wiring-") as td:
        root = pathlib.Path(td)
        plugin = root / "src" / "nmplugin"
        plugin.mkdir(parents=True)
        (plugin / "nvmtl_air_decode.h").write_text(dec_h, encoding="utf-8")
        (plugin / "air_metadata.c").write_text(fixture_c, encoding="utf-8")
        (plugin / "air_metadata.h").write_text(fixture_h, encoding="utf-8")
        if scan_production_sources(root, header_info):
            failures.append("air_metadata wiring positive fixture failed")
        for name in ("NVMTLLibraryLoad.m", "nvmtl_air_gateway.c",
                     "nvmtl_air_loader_strict.c"):
            path = plugin / name
            path.write_text("/* negative fixture */ nvmtl_air_metadata_init\n", encoding="utf-8")
            got = scan_production_sources(root, header_info)
            if not any(name in msg and
                       "air_metadata module must stay unwired; production file references it" in msg
                       for msg in got):
                failures.append(f"air_metadata wiring fixture {name} not rejected; got={got}")
            path.unlink()


def scan_production_sources(root: pathlib.Path,
                            header_info: dict | None = None) -> list[str]:
    failures: list[str] = []
    plugin_dir = root / "src" / "nmplugin"
    if not plugin_dir.is_dir():
        return ["missing src/nmplugin directory"]
    if header_info is None:
        header_path = plugin_dir / "nvmtl_air_decode.h"
        if not header_path.is_file():
            return ["missing src/nmplugin/nvmtl_air_decode.h"]
        header_info = parse_public_decoder_header(
            header_path.read_text(encoding="utf-8", errors="replace"))
    for p in sorted(plugin_dir.iterdir()):
        if not p.is_file() or p.suffix not in (".c", ".h", ".m", ".mm"):
            continue
        rel = p.relative_to(root).as_posix()
        text = p.read_text(encoding="utf-8", errors="replace")
        # Wiring checks run before all allowed-module / decoder special branches.
        if rel not in CONSTANTS_SOURCE_PATHS and "nvmtl_air_constants" in text:
            failures.append(
                f"constants module must stay unwired; production file references it: {p.name}")
        if rel not in AIR_METADATA_SOURCE_PATHS and air_metadata_reference(text):
            failures.append(
                f"air_metadata module must stay unwired; production file references it: {p.name}")
        if rel not in FUNCTION_BODY_SOURCE_PATHS and function_body_reference(text):
            failures.append(
                f"function_body module must stay unwired; production file references it: {p.name}")
        if rel in DECODER_SOURCE_PATHS:
            continue
        if rel in CONSTANTS_SOURCE_PATHS:
            failures.extend(constants_module_source_failures(header_info, rel, text))
            continue
        if rel in AIR_METADATA_SOURCE_PATHS:
            failures.extend(air_metadata_module_source_failures(header_info, rel, text))
            continue
        if rel in FUNCTION_BODY_SOURCE_PATHS:
            failures.extend(function_body_module_source_failures(header_info, rel, text))
            continue
        if rel in GATEWAY_SOURCE_PATHS:
            for token in sorted(set(DECODER_INTERFACE_RE.findall(text))):
                error = _gateway_interface_error(token, header_info)
                if error:
                    failures.append(f"gateway file {rel} {error}")
            continue
        if rel in STRICT_LOADER_SOURCE_PATHS:
            for token in sorted(set(DECODER_INTERFACE_RE.findall(text))):
                failures.append(
                    f"strict loader/compile file {rel} must not call the decoder directly: {token}"
                )
            for token in ("NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
                          "NVMTL_AIR_SEM_INST_GEP", "NVMTL_AIR_SEM_INST_STORE",
                          "NVMTL_AIR_SEM_ARG_KIND_BUFFER"):
                if token in text:
                    failures.append(
                        f"Item 319 opt-in interface must stay unused in production file {p.name}: {token}"
                    )
            continue
        if rel == "src/nmplugin/NVMTLLibraryLoad.m":
            if "nvmtl_air_decode" in text:
                failures.append("decoder must stay unwired; production file references it: NVMTLLibraryLoad.m")
            if "nvmtl_air_gateway" in text or "nullarc_air_gateway" in text:
                failures.append("NVMTLLibraryLoad.m must call the strict loader wrapper, not the gateway directly")
            for token in ("NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
                          "NVMTL_AIR_SEM_INST_GEP", "NVMTL_AIR_SEM_INST_STORE",
                          "NVMTL_AIR_SEM_ARG_KIND_BUFFER"):
                if token in text:
                    failures.append(
                        f"Item 319 opt-in interface must stay unused in production file {p.name}: {token}"
                    )
            continue
        if "nvmtl_air_decode" in text:
            failures.append(f"decoder must stay unwired; production file references it: {p.name}")
        if ("nvmtl_air_gateway" in text or "nullarc_air_gateway" in text or
                "NVMTL_AIR_GATEWAY" in text):
            failures.append(f"gateway must stay scoped to the strict loader/compile; production file references it: {p.name}")
        for token in ("NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
                      "NVMTL_AIR_SEM_INST_GEP", "NVMTL_AIR_SEM_INST_STORE",
                      "NVMTL_AIR_SEM_ARG_KIND_BUFFER"):
            if token in text:
                failures.append(
                    f"Item 319 opt-in interface must stay unused in production file {p.name}: {token}"
                )
    return failures


def _interface_fixture_failures(header_text: str, decoder_text: str,
                                gateway_c_text: str = "",
                                gateway_h_text: str = "/* gateway header */\n") -> list[str]:
    with tempfile.TemporaryDirectory(prefix="item319-interface-fixture-") as td:
        root = pathlib.Path(td)
        plugin = root / "src" / "nmplugin"
        plugin.mkdir(parents=True)
        (plugin / "nvmtl_air_decode.h").write_text(header_text, encoding="utf-8")
        (plugin / "nvmtl_air_decode.c").write_text(decoder_text, encoding="utf-8")
        (plugin / "nvmtl_air_gateway.c").write_text(gateway_c_text, encoding="utf-8")
        (plugin / "nvmtl_air_gateway.h").write_text(gateway_h_text, encoding="utf-8")
        header_info = parse_public_decoder_header(header_text)
        failures = scan_production_sources(root, header_info)
        failures.extend(
            audit_decoder_interface_contract(header_text, decoder_text, header_info)
        )
        return failures



def audit_function_body_module_fixtures(failures: list[str]) -> None:
    dec_h = read("src/nmplugin/nvmtl_air_decode.h")
    fixture_c = (
        '#include "nvmtl_air_function_body.h"\n'
        'int nv_fixture(const nvmtl_air_sem_module_t *mod, nvmtl_air_sem_type_t *e)\n'
        '{\n'
        '    if (!mod || !e) return 0;\n'
        '    return 0;\n'
        '}\n')
    fixture_h = ('#include "nvmtl_air_decode.h"\n'
                 '#define NV_FIXTURE_MAX 1\n')
    header_info = parse_public_decoder_header(dec_h)
    if (function_body_module_source_failures(header_info, "nvmtl_air_function_body.c", fixture_c) or
            function_body_module_source_failures(header_info, "nvmtl_air_function_body.h", fixture_h)):
        failures.append("function_body read-only positive fixture failed")
    cases = (
        ("undeclared decoder interface", "nvmtl_air_function_body.c",
         fixture_c + "\n#if 0\nextern int nvmtl_air_decode_undeclared_probe(void);\n#endif\n",
         "undefined decoder interface: nvmtl_air_decode_undeclared_probe"),
        ("header undeclared decoder interface", "nvmtl_air_function_body.h",
         fixture_h + "\nextern int nvmtl_air_decode_undeclared_hdr_probe(void);\n",
         "undefined decoder interface: nvmtl_air_decode_undeclared_hdr_probe"),
        ("unexecuted branch file I/O", "nvmtl_air_function_body.c",
         fixture_c + '\nstatic void dead_io(void) { if (0) { extern long write(int, const void *, unsigned long); (void)write(1, "", 0); } }\n',
         "forbidden file I/O call: write"),
        ("header file I/O", "nvmtl_air_function_body.h",
         fixture_h + "\n#include <stdio.h>\n", "forbidden file I/O include"),
    )
    for label, rel, text, needle in cases:
        got = function_body_module_source_failures(header_info, rel, text)
        if not any(needle in msg for msg in got):
            failures.append(
                f"function_body fixture {label!r} missing expected failure {needle!r}; got={got}")
    with tempfile.TemporaryDirectory(prefix="item319-function-body-wiring-") as td:
        root = pathlib.Path(td)
        plugin = root / "src" / "nmplugin"
        plugin.mkdir(parents=True)
        (plugin / "nvmtl_air_decode.h").write_text(dec_h, encoding="utf-8")
        (plugin / "nvmtl_air_function_body.c").write_text(fixture_c, encoding="utf-8")
        (plugin / "nvmtl_air_function_body.h").write_text(fixture_h, encoding="utf-8")
        if scan_production_sources(root, header_info):
            failures.append("function_body wiring positive fixture failed")
        for name in ("NVMTLLibraryLoad.m", "nvmtl_air_gateway.c",
                     "nvmtl_air_loader_strict.c"):
            path = plugin / name
            path.write_text("/* negative fixture */ nvmtl_afb_body_begin\n", encoding="utf-8")
            got = scan_production_sources(root, header_info)
            if not any(name in msg and
                       "function_body module must stay unwired; production file references it" in msg
                       for msg in got):
                failures.append(f"function_body wiring fixture {name} not rejected; got={got}")
            path.unlink()


def audit_interface_contract_fixtures(failures: list[str]) -> int:
    header = (
        "#define NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS 4u\n"
        "typedef enum { NVMTL_AIR_DECODE_OK = 0 } nvmtl_air_decode_status_t;\n"
        "typedef struct { uint32_t kind; } nvmtl_air_sem_inst_t;\n"
        "int nvmtl_air_decode_to_text(const nvmtl_air_sem_inst_t *mod, "
        "char *out, size_t out_cap);\n"
    )
    decoder = (
        '#include "nvmtl_air_decode.h"\n'
        "int nvmtl_air_decode_to_text(const nvmtl_air_sem_inst_t *mod,\n"
        "                             char *out, size_t out_cap)\n"
        "{\n"
        "    (void)mod; (void)out; (void)out_cap;\n"
        "    return 0;\n"
        "}\n"
    )
    gateway = (
        '#include "nvmtl_air_decode.h"\n'
        "int gw_probe(const nvmtl_air_sem_inst_t *m, char *o, size_t c)\n"
        "{\n"
        "    return nvmtl_air_decode_to_text(m, o, c) == NVMTL_AIR_DECODE_OK\n"
        "        ? (int)NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS : 0;\n"
        "}\n"
    )
    cases = (
        (
            "legitimate public interfaces pass",
            header, decoder, gateway,
            None,
        ),
        (
            "deliberately missing macro rejected",
            header.replace("#define NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS 4u\n", ""),
            decoder, gateway,
            "undefined decoder interface: NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
        ),
        (
            "deliberately missing typedef rejected",
            header.replace(
                "typedef struct { uint32_t kind; } nvmtl_air_sem_inst_t;\n", ""),
            decoder, gateway,
            "undefined decoder interface: nvmtl_air_sem_inst_t",
        ),
        (
            "signature drift rejected",
            header,
            decoder.replace("const nvmtl_air_sem_inst_t *mod,", "nvmtl_air_sem_inst_t *mod,"),
            gateway,
            "public decoder interface signature drift: nvmtl_air_decode_to_text",
        ),
        (
            "missing implementation rejected",
            header + "int nvmtl_air_decode_extra(void);\n",
            decoder,
            gateway,
            "public decoder interface missing implementation: nvmtl_air_decode_extra",
        ),
        (
            "undeclared source export rejected",
            header,
            decoder + "int nvmtl_air_decode_extra(void) { return 0; }\n",
            gateway,
            "decoder source defines undeclared public function: nvmtl_air_decode_extra",
        ),
    )
    for label, hdr, src, gw, expected in cases:
        found = _interface_fixture_failures(hdr, src, gw)
        if expected is None:
            if found:
                failures.append(
                    f"interface audit fixture {label!r} failed unexpectedly: {found}"
                )
        elif not any(expected in f for f in found):
            failures.append(
                f"interface audit fixture {label!r} missing expected failure "
                f"{expected!r}; got={found}"
            )
    return len(cases)


def audit(failures: list[str]) -> None:
    dec_h = read("src/nmplugin/nvmtl_air_decode.h")
    dec_c = read("src/nmplugin/nvmtl_air_decode.c")
    test_c = read("tests/test_item319_air_buffer_ops.c")
    library_load = read("src/nmplugin/NVMTLLibraryLoad.m")
    cache_ver = read("src/nmplugin/nvmtl_cache_version.h")
    cache_rec = read("src/nmplugin/nvmtl_cache_rec.h")
    header_info = parse_public_decoder_header(dec_h)

    for tok in (
        "NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
        "NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR",
        "NVMTL_AIR_SEMANTIC_FLAGS_KNOWN",
        "NVMTL_AIR_SEM_MAX_INSTRS",
        "NVMTL_AIR_SEM_VALUE_INSTRUCTION",
        "NVMTL_AIR_SEM_INST_GEP",
        "NVMTL_AIR_SEM_INST_CAST",
        "NVMTL_AIR_SEM_INST_LOAD",
        "NVMTL_AIR_SEM_INST_ADD",
        "NVMTL_AIR_SEM_INST_STORE",
        "NVMTL_AIR_SEM_INST_FLAG_INBOUNDS",
        "NVMTL_AIR_SEM_INST_FLAG_NUW",
        "NVMTL_AIR_SEM_INST_FLAG_NSW",
        "NVMTL_AIR_SEM_INST_FLAG_VOLATILE",
        "NVMTL_AIR_SEM_ARG_KIND_BUFFER",
        "NVMTL_AIR_SEM_ARG_KIND_THREAD_POS_GRID",
        "NVMTL_AIR_SEM_ACCESS_READ_WRITE",
        "nvmtl_air_sem_inst_t",
        "nvmtl_air_sem_arg_t",
        "Supported AIR semantic records: none yet",
    ):
        if tok not in dec_h:
            failures.append(f"decoder header missing token: {tok!r}")

    for tok in (
        "NV_FUNC_CODE_INST_BINOP",
        "NV_FUNC_CODE_INST_CAST",
        "NV_FUNC_CODE_INST_LOAD",
        "NV_FUNC_CODE_INST_GEP",
        "NV_FUNC_CODE_INST_STORE",
        "NV_GEP_WIRE_FLAGS_INBOUNDS",
        "NV_GEP_WIRE_FLAGS_INBOUNDS_NUW",
        "nv_sem_inst_gep",
        "nv_sem_inst_binop",
        "nv_sem_inst_cast",
        "nv_sem_inst_load",
        "nv_sem_inst_store",
        "nv_sem_validate_buffer_meta",
        "nv_sem_validate_arg_desc",
        "nv_tb_inst_line",
        "nv_tb_value_untyped",
        "NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
    ):
        if tok not in dec_c:
            failures.append(f"decoder source missing token: {tok!r}")

    for bad, pat in FORBIDDEN_CALL_RES:
        if re.search(pat, dec_c):
            failures.append(f"decoder must not contain {bad}")
    for needle in FORBIDDEN_DECODER_NEEDLES:
        if needle in dec_c:
            failures.append(f"decoder must not reference {needle!r}")

    failures.extend(audit_decoder_interface_contract(dec_h, dec_c, header_info))
    failures.extend(scan_production_sources(ROOT, header_info))
    fixture_start = len(failures)
    fixture_checks = audit_interface_contract_fixtures(failures)
    if len(failures) == fixture_start:
        print(f"item319 interface audit self-tests: {fixture_checks} checks OK")
    audit_constants_object(ROOT, failures)
    audit_constants_module_fixtures(failures)
    audit_air_metadata_module_fixtures(failures)
    audit_function_body_module_fixtures(failures)

    for anchor in ("air-runtime/libLLVM.dylib", "LLVMParseBitcodeInContext2", "NVMTL_AIR_OPT"):
        if anchor not in library_load:
            failures.append(f"legacy cold-decode anchor missing: {anchor!r}")
    if '#define NVMTL_CACHE_CONTRACT_VERSION "a1"' not in cache_ver:
        failures.append("NVMTL_CACHE_CONTRACT_VERSION must remain a1")
    if "NVMTL_CACHE_KIND_AIR_TEXT = 3" not in cache_rec:
        failures.append("NVMTL_CACHE_KIND_AIR_TEXT must remain 3")

    for tok in (
        "item319_add_one", "item319_add_seven", "item319_add_two_buffers",
        "item319_add_flagged", "item319_add_at0",
        "kGoldenAddOne", "kGoldenAddSeven", "kGoldenTwoBuffers",
        "kGoldenFlagged", "kGoldenAt0",
        "NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
        "NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR",
        "NVMTL_AIR_SEM_INST_FLAG_INBOUNDS",
        "NVMTL_AIR_SEM_INST_FLAG_NUW",
        "NVMTL_AIR_SEM_INST_FLAG_NSW",
        "NVMTL_AIR_SEM_INST_FLAG_VOLATILE",
        "eval_kernel",
        "frontend_case",
        "store to read-only buffer",
        "load from write-only buffer",
        "unreachable metadata record",
        "instruction count limit",
        "bit 1 flag remains unknown",
        "known vertex vbo flag refuses compute instructions",
        "unknown flag bit 4",
    ):
        if tok not in test_c:
            failures.append(f"test harness missing token: {tok!r}")

    # Privacy: no absolute user/volume paths in the new files.
    private_prefixes = ("/" + "Users" + "/", "/" + "Volumes" + "/")
    for rel in (
        "src/nmplugin/nvmtl_air_decode.h", "src/nmplugin/nvmtl_air_decode.c",
        "tests/test_item319_air_buffer_ops.c", "tests/test_item319_air_buffer_ops.py",
        "docs/item319-air-buffer-ops.md",
    ):
        path = ROOT / rel
        if not path.is_file():
            failures.append(f"missing required Item 319 file: {rel}")
            continue
        txt = path.read_text(encoding="utf-8")
        if any(pref in txt for pref in private_prefixes):
            failures.append(f"private absolute path in {rel}")

    if not DOC.is_file():
        failures.append("missing docs/item319-air-buffer-ops.md")
    else:
        doc = DOC.read_text(encoding="utf-8").lower()
        for tok in (
            "item 319", "hand-authored", "apple", "xcrun", "metal",
            "unavailable", "mesa_dir", "release", "debug", "asan", "ubsan",
            "unwired", "a1", "fixed record", "relative", "buffer", "add",
            "store", "gep", "alignment", "address space", "flags",
            "negative",
        ):
            if tok not in doc:
                failures.append(f"doc missing token: {tok!r}")


def audit_dylib(dylib: pathlib.Path, failures: list[str]) -> None:
    proc = run(["otool", "-L", str(dylib)])
    if proc.returncode != 0:
        failures.append("otool -L failed on frontend dylib")
        return
    for line in proc.stdout.splitlines()[1:]:
        dep = line.strip().split(" (", 1)[0]
        if not dep or dep.startswith("@rpath/libnullarc_air_nir.dylib"):
            continue
        for needle in FORBIDDEN_DYLIB_DEPS:
            if needle in dep:
                failures.append(f"forbidden dylib dependency {dep!r} contains {needle!r}")
        if not (dep.startswith("/usr/lib/") or dep.startswith("/System/Library/")):
            failures.append(f"unexpected non-system dylib dependency: {dep!r}")
    proc = run(["nm", "-gU", str(dylib)])
    if proc.returncode != 0:
        failures.append("nm -gU failed on frontend dylib")
        return
    visible = set()
    for line in proc.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[-2] == "T":
            visible.add(parts[-1])
    if visible != EXPECTED_DYLIB_EXPORTS:
        failures.append(f"dylib exports mismatch: got={sorted(visible)}")
    proc = run(["nm", "-u", str(dylib)])
    if proc.returncode != 0:
        failures.append("nm -u failed on frontend dylib")
        return
    for line in proc.stdout.splitlines():
        sym = line.strip().split(" (", 1)[0]
        if not sym or sym in ("_mh_execute_header", "_popen", "_system"):
            # _popen/_system are pre-existing imports of the external Mesa
            # util build linked into libnullarc_air_nir.dylib; the original
            # decoder source itself is separately audited to contain no such
            # call and the standalone gateway/dlopen-free link path is covered
            # by the Item 317 dependency/link regressions.
            continue
        if FORBIDDEN_IMPORT_RE.match(sym):
            failures.append(f"forbidden undefined/imported symbol in dylib: {sym}")


def build_and_run_hermetic(tmp: pathlib.Path, failures: list[str]) -> str:
    binary = tmp / "test_item319_air_buffer_ops"
    cc = os.environ.get("CC", "cc")
    proc = run([
        cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-Isrc/nmplugin", str(TEST_C), str(DECODER_C), "-o", str(binary),
    ])
    if proc.returncode != 0:
        failures.append("C harness hermetic build failed:\n" + proc.stdout)
        return ""
    env = dict(os.environ)
    env["ASAN_OPTIONS"] = "detect_leaks=0"
    proc = run([str(binary)], env=env)
    if proc.returncode != 0 or "failures=0" not in proc.stdout:
        failures.append("hermetic C harness run failed:\n" + proc.stdout)
        return proc.stdout
    return proc.stdout.strip()


def audit_decoder_object(tmp: pathlib.Path, failures: list[str]) -> None:
    obj = tmp / "nvmtl_air_decode.o"
    cc = os.environ.get("CC", "cc")
    proc = run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                "-Isrc/nmplugin", "-c", str(DECODER_C), "-o", str(obj)])
    if proc.returncode != 0:
        failures.append("decoder object build failed:\n" + proc.stdout)
        return
    nm = shutil.which("nm") or "/usr/bin/nm"
    proc = run([nm, "-g", str(obj)])
    if proc.returncode != 0:
        failures.append("decoder object nm audit failed")
        return
    if "_nvmtl_air_decode_semantic_ex" not in proc.stdout:
        failures.append("decoder object missing semantic_ex symbol")
    if "_nvmtl_air_decode_to_text" not in proc.stdout:
        failures.append("decoder object missing to_text symbol")
    exported = set()
    for sym in re.findall(r"(?m)^[0-9A-Fa-f]+\s+[TDSB]\s+(\S+)\s*$", proc.stdout):
        exported.add(sym)
        if not sym.startswith("_nvmtl_air_decode_"):
            failures.append(f"unexpected decoder global symbol: {sym}")
    header_info = parse_public_decoder_header(read("src/nmplugin/nvmtl_air_decode.h"))
    expected_exports = {"_" + name for name in header_info["functions"]}
    if exported != expected_exports:
        failures.append(
            "decoder object export drift: "
            f"got={sorted(exported)} expected={sorted(expected_exports)}"
        )


def mesa_variants() -> list[tuple[str, pathlib.Path]]:
    mesa_dir = os.environ.get("MESA_DIR", "").strip()
    mesa_build = os.environ.get("MESA_BUILD", "").strip()
    if not mesa_dir:
        return []
    base = pathlib.Path(mesa_dir)
    if mesa_build:
        return [("custom", pathlib.Path(mesa_build))]
    variants = []
    rel = base / "build"
    dbg = base / "build-dbg"
    if rel.is_dir():
        variants.append(("release", rel))
    if dbg.is_dir():
        variants.append(("debug", dbg))
    if not variants:
        return [("release", rel)]
    return variants


def run_frontend_variant(label: str, mesa_build: pathlib.Path,
                         tmp: pathlib.Path, failures: list[str]) -> list[str]:
    vdir = tmp / f"frontend-{label}"
    vdir.mkdir(parents=True, exist_ok=True)
    dylib = vdir / "libnullarc_air_nir.dylib"
    genv = dict(os.environ)
    genv["MESA_DIR"] = os.environ.get("MESA_DIR", "").strip()
    genv["MESA_BUILD"] = str(mesa_build)
    genv["TMPDIR"] = str(tmp)
    proc = run(["sh", str(BUILD_DYLIB), str(dylib)], env=genv)
    if proc.returncode != 0 or not dylib.is_file():
        failures.append(f"could not build {label} libnullarc_air_nir.dylib:\n" + proc.stdout)
        return []
    audit_dylib(dylib, failures)

    binary = vdir / "test_item319_air_buffer_ops_fe"
    cc = os.environ.get("CC", "cc")
    proc = run([
        cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-DITEM319_HAVE_FRONTEND=1", "-Isrc/nmplugin",
        str(TEST_C), str(DECODER_C),
        "-L" + str(vdir), "-lnullarc_air_nir", "-Wl,-rpath," + str(vdir),
        "-o", str(binary),
    ])
    if proc.returncode != 0:
        failures.append(f"{label} frontend harness build failed:\n" + proc.stdout)
        return []
    env = dict(os.environ)
    env["ASAN_OPTIONS"] = "detect_leaks=0"
    proc = run([str(binary)], env=env)
    if proc.returncode != 0 or "failures=0" not in proc.stdout:
        failures.append(f"{label} frontend harness run failed:\n" + proc.stdout)
        return []
    evidence = [ln for ln in proc.stdout.splitlines() if ln.startswith("EVIDENCE ")]
    labels = [ln.split()[1] for ln in evidence]
    if tuple(labels) != EXPECTED_FIXTURES:
        failures.append(f"{label} evidence fixtures mismatch: got={labels}")
    print(proc.stdout.strip())
    return evidence


def main() -> int:
    failures: list[str] = []
    audit(failures)
    if failures:
        for msg in failures:
            print(f"FAIL: {msg}", file=sys.stderr)
        print(f"test_item319_air_buffer_ops: {len(failures)} audit violation(s)",
              file=sys.stderr)
        return 1

    build_root = ROOT / "build"
    build_root.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item319-air-buffer-ops-",
                                        dir=str(build_root)))
    try:
        audit_decoder_object(tmp, failures)
        hermetic = build_and_run_hermetic(tmp, failures)
        if failures:
            for msg in failures:
                print(f"FAIL: {msg}", file=sys.stderr)
            print(f"test_item319_air_buffer_ops: {len(failures)} failure(s)",
                  file=sys.stderr)
            return 1
        print(hermetic)

        variants = mesa_variants()
        if not variants:
            print("test_item319_air_buffer_ops: OK (hermetic decode/text/evaluator/"
                  "negative checks; real AIR frontend parity skipped: set MESA_DIR "
                  "and MESA_BUILD to an external Mesa build tree; Metal compiler "
                  "unavailable so fixtures are hand-authored bitcode)")
            return 0

        evidence_by_label: dict[str, list[str]] = {}
        for label, mesa_build in variants:
            evidence = run_frontend_variant(label, mesa_build, tmp, failures)
            evidence_by_label[label] = evidence

        if len(variants) > 1:
            base = evidence_by_label.get(variants[0][0], [])
            for label, _ in variants[1:]:
                other = evidence_by_label.get(label, [])
                if base != other:
                    failures.append(
                        f"release/debug evidence mismatch: {variants[0][0]} vs {label}"
                    )
            if not failures:
                print("test_item319_air_buffer_ops: release/debug evidence identical "
                      f"({len(base)} fixtures)")

        if failures:
            for msg in failures:
                print(f"FAIL: {msg}", file=sys.stderr)
            print(f"test_item319_air_buffer_ops: {len(failures)} failure(s)",
                  file=sys.stderr)
            return 1
        print("test_item319_air_buffer_ops: OK (hermetic decode/text/evaluator/"
              "negative checks + actual AIR frontend through libnullarc_air_nir.dylib: "
              "uint buffer read/add/write NIR/ACO ISA/ABI parity, hand-authored "
              "bitcode; strictly CPU-only)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
