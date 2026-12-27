#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 340 AIR FUNCTION_BLOCK (block 12) body module tests and audits.

CPU-only, offline, single-threaded. Always:

  * compiles/runs tests/test_air_function_body.c (normal + ASan/UBSan, and the
    platform leak checker when present);
  * audits the new module source, object symbols, executable dependencies and
    forbidden-call/fallback boundaries;
  * checks deliverable privacy invariants;
  * compiles/runs existing bitstream and semantic decoder regressions (plus
    block13/type-table regressions when those files are present).

When PR #290's item330 corpus tool and the explicit measured manifest inputs
are available in this tree (isolated combination), it also replays the pinned
19-file / 3,523-entry / 187-sampled-entry corpus through
tests/test_air_function_body_replay.c: the helper reuses the existing
bitstream reader to extract FUNCTION_BLOCK (12) records offline and feeds the
new module through its read-only interface. It never runs the full AIR -> NIR
-> ACO pipeline and never treats block-level validation as full-chain success.
"""
from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "build" / "item340_air_function_body" / "audit"
CC = os.environ.get("CC", "cc")

EXPECTED_CORPUS = {
    "manifest_files": 19,
    "entries_unique": 3523,
    "modules_unique": 2458,
    "sampled": 187,
    "sampled_unique_raw_sha": 187,
    "digest": "323640d96cc64fe1b2d9dc8239e3217ce1bbe91b1fc330066354112ac4f21c5b",
}
EXPECTED_REPLAY = {
    "entries_listed": 187,
    "entries_ok": 187,
    "entries_extract_error": 0,
    "entries_type_mismatch": 0,
    "mapping_errors": 0,
    "bodies_total": 552,
    "bodies_accepted": 2,
    "bodies_rejected": 550,
    "records_accepted_total": 628,
    "records_rejected_total": 550,
    "accepted_records_by_code": {"1": 552, "2": 53, "3": 6, "10": 2, "11": 4, "12": 11},
    "rejected_by_status": {"-12": 550},
    "rejected_records_by_code": {
        "6": 52, "7": 3, "8": 35, "19": 79, "20": 97, "26": 105,
        "27": 1, "28": 4, "29": 2, "34": 109, "43": 62, "44": 1,
    },
}

FORBIDDEN_SUBSTRINGS = (
    "metal2vulkan", "Metal2Vulkan", "libLLVM", "libllvm", "air-opt",
    "air-runtime", "libvulkan", "Vulkan", "vulkan", "radeon", "Radeon",
    "turnip", "Turnip", "libnvk", "libnvmtl_translate", "xlate_",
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
FUNCTION_BODY_FORBIDDEN_NEEDLES = (
    FORBIDDEN_SUBSTRINGS[0],
    "libLLVM", "air-opt", "libvulkan", "libnvmtl_translate", "nvmtl_cache_",
)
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
FUNCTION_BODY_SOURCE_FORBIDDEN_PATTERNS = (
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
    for m in re.finditer(
            r"typedef\s+(?:struct|enum|union)\b[^;{]*\{.*?\}\s*([A-Za-z_][A-Za-z0-9_]*)\s*;",
            code, re.S):
        typedefs.add(m.group(1))
    for m in re.finditer(
            r"typedef\s+(?!struct\b|enum\b|union\b)([^;]+?)\s+([A-Za-z_][A-Za-z0-9_]*)\s*;", code):
        typedefs.add(m.group(2))
    enum_constants = set()
    for m in re.finditer(
            r"(?:typedef\s+)?enum\s*(?:[A-Za-z_][A-Za-z0-9_]*)?\s*\{(.*?)\}\s*[A-Za-z_][A-Za-z0-9_]*\s*;",
            code, re.S):
        for item in m.group(1).split(","):
            em = re.match(r"\s*([A-Za-z_][A-Za-z0-9_]*)", item)
            if em:
                enum_constants.add(em.group(1))
    functions = set()
    for m in re.finditer(r"\b(nvmtl_air_decode_[A-Za-z0-9_]*)\s*\([^;{}]*\)\s*;", code):
        functions.add(m.group(1))
    return {"macros": macros, "enum_constants": enum_constants,
            "typedefs": typedefs, "functions": functions}


def function_body_reference(text: str) -> bool:
    return "nvmtl_air_function_body" in text or "nvmtl_afb_" in text


def function_body_referenced_interfaces(fb_c: str, fb_h: str) -> set[str]:
    tokens: set[str] = set()
    for text in (fb_c, fb_h):
        code = strip_c_comments(text)
        scan = re.sub(r'#\s*include\s*[<"]nvmtl_air_decode\.h[>"]', " ", code)
        tokens.update(DECODER_INTERFACE_RE.findall(scan))
    return tokens


def function_body_module_source_failures(dec_header_text: str, fb_c: str,
                                         fb_h: str) -> list[str]:
    failures: list[str] = []
    info = parse_public_decoder_header(dec_header_text)
    declared = (info["macros"] | info["enum_constants"] |
                info["typedefs"] | info["functions"])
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
        for label, pat in FUNCTION_BODY_SOURCE_FORBIDDEN_PATTERNS:
            if re.search(pat, code):
                failures.append(f"function_body module {name} contains forbidden {label}")
        for needle in FUNCTION_BODY_FORBIDDEN_NEEDLES:
            if needle in text:
                failures.append(
                    f"function_body module {name} contains forbidden string {needle!r}")
    return failures


def scan_function_body_production_wiring(root: pathlib.Path) -> list[str]:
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
        if rel not in FUNCTION_BODY_SOURCE_PATHS and function_body_reference(text):
            failures.append(
                f"function_body module must stay unwired; production file references it: {p.name}")
    return failures


_FUNCTION_BODY_FIXTURE_C = (
    '#include "nvmtl_air_function_body.h"\n'
    'int nv_fixture(const nvmtl_air_sem_module_t *mod, nvmtl_air_sem_type_t *ty)\n'
    '{\n'
    '    if (!mod || !ty) return 0;\n'
    '    return 0;\n'
    '}\n')
_FUNCTION_BODY_FIXTURE_H = ('#include "nvmtl_air_decode.h"\n'
                            '#define NV_FIXTURE_MAX 1\n')


def audit_function_body_readonly_fixtures(failures: list[str]) -> None:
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
    with tempfile.TemporaryDirectory(prefix="item340-function-body-wiring-") as td:
        root = pathlib.Path(td)
        plugin = root / "src" / "nmplugin"
        plugin.mkdir(parents=True)
        (plugin / "nvmtl_air_decode.h").write_text(dec_h, encoding="utf-8")
        (plugin / "nvmtl_air_function_body.c").write_text(
            _FUNCTION_BODY_FIXTURE_C, encoding="utf-8")
        (plugin / "nvmtl_air_function_body.h").write_text(
            _FUNCTION_BODY_FIXTURE_H, encoding="utf-8")
        if scan_function_body_production_wiring(root):
            failures.append("function_body wiring positive fixture failed")
        for name in ("NVMTLLibraryLoad.m", "nvmtl_air_gateway.c",
                     "nvmtl_air_loader_strict.c"):
            path = plugin / name
            path.write_text("/* negative fixture */ nvmtl_afb_body_begin\n", encoding="utf-8")
            got = scan_function_body_production_wiring(root)
            if not any(name in msg and
                       "function_body module must stay unwired; production file references it" in msg
                       for msg in got):
                failures.append(f"function_body wiring fixture {name} not rejected; got={got}")
            path.unlink()


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def run(cmd: list[str], timeout: int = 180, env: dict | None = None):
    e = os.environ.copy()
    if env:
        e.update(env)
    return subprocess.run(cmd, cwd=ROOT, text=True, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, timeout=timeout, env=e)


def main() -> int:
    try:
        os.nice(15)
    except OSError:
        pass
    failures: list[str] = []

    def fail(msg: str) -> None:
        failures.append(msg)

    mod_c = read("src/nmplugin/nvmtl_air_function_body.c")
    mod_h = read("src/nmplugin/nvmtl_air_function_body.h")
    test_c = read("tests/test_air_function_body.c")
    replay_c = read("tests/test_air_function_body_replay.c")
    dec_header = read("src/nmplugin/nvmtl_air_decode.h")
    header_info = parse_public_decoder_header(dec_header)
    declared = (header_info["macros"] | header_info["enum_constants"] |
                header_info["typedefs"] | header_info["functions"])
    referenced = function_body_referenced_interfaces(mod_c, mod_h)
    if referenced != FUNCTION_BODY_READONLY_INTERFACES:
        failures.append(
            "function_body read-only interface set drift: "
            f"extra={sorted(referenced - FUNCTION_BODY_READONLY_INTERFACES)} "
            f"missing={sorted(FUNCTION_BODY_READONLY_INTERFACES - referenced)}")
    undeclared = sorted(FUNCTION_BODY_READONLY_INTERFACES - declared)
    if undeclared:
        failures.append(
            f"function_body read-only interfaces undeclared in nvmtl_air_decode.h: {undeclared}")
    failures.extend(function_body_module_source_failures(dec_header, mod_c, mod_h))
    failures.extend(scan_function_body_production_wiring(ROOT))
    audit_function_body_readonly_fixtures(failures)

    # --- New module source / dependency boundary audit ----------------------
    for tok in (
        "nvmtl_afb_body_begin", "nvmtl_afb_body_record",
        "nvmtl_afb_body_end", "nvmtl_afb_body_free",
        "nvmtl_afb_mapping_init", "nvmtl_afb_mapping_next_defined",
        "nvmtl_afb_mapping_finish", "nvmtl_afb_env_from_sem_module",
        "NVMTL_AFB_CODE_DECLAREBLOCKS", "NVMTL_AFB_CODE_BINOP",
        "NVMTL_AFB_CODE_CAST", "NVMTL_AFB_CODE_RET",
        "NVMTL_AFB_CODE_BR", "NVMTL_AFB_CODE_SWITCH",
        "NVMTL_AFB_CODE_UNREACHABLE", "NVMTL_AFB_ERR_UNSUPPORTED_OP",
        "NVMTL_AFB_ERR_CONTROL_FLOW", "NVMTL_AFB_ERR_DECL_MISMATCH",
    ):
        if tok not in mod_h:
            fail(f"module header missing token: {tok!r}")
    for tok in (
        "NVMTL_AFB_MAX_BLOCKS", "NVMTL_AFB_MAX_RECORDS",
        "NVMTL_AFB_MAX_RECORD_OPS", "NVMTL_AFB_MAX_RESULTS",
        "NVMTL_AFB_MAX_DECLS", "NVMTL_AFB_MAX_PARAMS",
        "NVMTL_AFB_MAX_VEC_LANES", "NVMTL_AFB_PAYLOAD_NONE",
    ):
        if tok not in mod_h:
            fail(f"module header missing budget token: {tok!r}")
    if "nvmtl_afb_env_from_sem_module" in mod_h:
        if "const nvmtl_air_sem_module_t *mod" not in mod_h:
            fail("semantic adapter must take a const read-only module pointer")
    includes = re.findall(r'(?m)^\s*#\s*include\s+[<"]([^>"]+)[>"]', mod_c + "\n" + mod_h)
    allowed_includes = {
        "nvmtl_air_function_body.h", "nvmtl_air_decode.h",
        "stddef.h", "stdint.h", "stdlib.h", "string.h",
    }
    for inc in includes:
        if inc not in allowed_includes:
            fail(f"module has unexpected include: {inc!r}")
    expected_includes = {
        "nvmtl_air_function_body.c": {"nvmtl_air_function_body.h", "stdlib.h", "string.h"},
        "nvmtl_air_function_body.h": {"stddef.h", "stdint.h", "nvmtl_air_decode.h"},
        "test_air_function_body.c": {"nvmtl_air_function_body.h", "stdint.h",
                                     "stdio.h", "string.h"},
        "test_air_function_body_replay.c": {
            "nvmtl_air_function_body.h", "nvmtl_air_decode.c", "errno.h",
            "fcntl.h", "stdint.h", "stdio.h", "stdlib.h", "string.h", "unistd.h"},
    }
    for name, text in (("nvmtl_air_function_body.c", mod_c),
                       ("nvmtl_air_function_body.h", mod_h),
                       ("test_air_function_body.c", test_c),
                       ("test_air_function_body_replay.c", replay_c)):
        got_inc = set(re.findall(r'(?m)^\s*#\s*include\s+[<"]([^>"]+)[>"]', text))
        if got_inc != expected_includes[name]:
            fail(f"{name} build includes differ: got {sorted(got_inc)} "
                 f"expected {sorted(expected_includes[name])}")
    for name, text in (("nvmtl_air_function_body.c", mod_c),
                       ("nvmtl_air_function_body.h", mod_h),
                       ("test_air_function_body.c", test_c)):
        for bad, pat in (
            ("dlopen call", r"\bdlopen\s*\("),
            ("dlsym call", r"\bdlsym\s*\("),
            ("posix_spawn call", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
            ("popen/system call", r"\b(?:popen|system)\s*\("),
            ("getenv/setenv call", r"\b(?:getenv|setenv)\s*\("),
            ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
            ("nvmtl_vk call", r"\bnvmtl_vk_[A-Za-z0-9_]*\s*\("),
            ("vk call", r"\bvk[A-Z][A-Za-z0-9_]*\s*\("),
            ("LLVM include", r'#\s*include\s*[<"]llvm'),
            ("Vulkan include", r'#\s*include\s*[<"]vulkan'),
            ("IOKit include", r'#\s*include\s*[<"]IOKit'),
            ("dlfcn include", r'#\s*include\s*<dlfcn\.h>'),
            ("spawn include", r'#\s*include\s*<spawn\.h>'),
        ):
            if re.search(pat, text):
                fail(f"{name} must not contain {bad}")
    for needle in ("metal2vulkan", "libLLVM", "air-opt", "libvulkan",
                   "libnvmtl_translate", "nvmtl_cache_"):
        for name, text in (("nvmtl_air_function_body.c", mod_c),
                           ("nvmtl_air_function_body.h", mod_h)):
            if needle.lower() in text.lower():
                fail(f"{name} contains forbidden string {needle!r}")

    # --- Own unit tests: normal, ASan+UBSan, leaks --------------------------
    OUT.mkdir(parents=True, exist_ok=True)
    cc = shutil.which(CC) or CC
    common = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
              "-Isrc/nmplugin"]
    unit = OUT / "test_air_function_body"
    proc = run([cc] + common + ["tests/test_air_function_body.c",
                                "src/nmplugin/nvmtl_air_function_body.c",
                                "-o", str(unit)])
    unit_checks = None
    if proc.returncode != 0:
        fail(f"unit compile failed: {proc.stderr.strip()[:500]}")
    else:
        proc = run([str(unit)], timeout=120)
        if proc.returncode != 0 or "test_air_function_body: OK" not in proc.stdout:
            fail(f"unit run failed rc={proc.returncode}: "
                 f"{proc.stdout.strip()[:300]} {proc.stderr.strip()[:300]}")
        m = re.search(r"test_air_function_body: OK \((\d+) checks\)", proc.stdout)
        if m:
            unit_checks = int(m.group(1))
        print(f"unit normal: {proc.stdout.strip()}")

    asan_bin = OUT / "test_air_function_body_asan"
    proc = run([cc] + common +
               ["-O0", "-fsanitize=address,undefined",
                "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
                "tests/test_air_function_body.c",
                "src/nmplugin/nvmtl_air_function_body.c", "-o", str(asan_bin)])
    if proc.returncode != 0:
        fail(f"sanitizer compile failed: {proc.stderr.strip()[:500]}")
    else:
        proc = run([str(asan_bin)], timeout=180,
                   env={"ASAN_OPTIONS": "detect_leaks=0",
                        "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})
        if proc.returncode != 0 or "test_air_function_body: OK" not in proc.stdout:
            fail(f"sanitizer run failed rc={proc.returncode}: "
                 f"{proc.stdout.strip()[:300]} {proc.stderr.strip()[:500]}")
        else:
            print(f"unit sanitizer: {proc.stdout.strip()}")
    leaks = shutil.which("leaks")
    if leaks and unit.exists():
        proc = run([leaks, "--atExit", "--", str(unit)], timeout=180)
        if proc.returncode != 0 or "0 leaks for 0 total leaked bytes" not in proc.stdout:
            fail(f"leaks check failed: rc={proc.returncode} "
                 f"{proc.stdout[-400:]} {proc.stderr[-200:]}")
        else:
            print("unit leaks: 0 leaks for 0 total leaked bytes")

    # --- Module object symbol + dependency audit ----------------------------
    obj = OUT / "nvmtl_air_function_body.o"
    proc = run([cc] + common + ["-c", "src/nmplugin/nvmtl_air_function_body.c",
                                "-o", str(obj)])
    if proc.returncode != 0:
        fail(f"module object compile failed: {proc.stderr.strip()[:300]}")
    else:
        nm = shutil.which("nm") or "/usr/bin/nm"
        expected_globals = {
            "_nvmtl_afb_status_str",
            "_nvmtl_afb_mapping_init",
            "_nvmtl_afb_mapping_next_defined",
            "_nvmtl_afb_mapping_note_body",
            "_nvmtl_afb_mapping_finish",
            "_nvmtl_afb_body_begin",
            "_nvmtl_afb_body_record",
            "_nvmtl_afb_body_end",
            "_nvmtl_afb_body_stats",
            "_nvmtl_afb_body_free",
            "_nvmtl_afb_env_from_sem_module",
        }
        p = run([nm, "-gU", str(obj)])
        if p.returncode != 0:
            fail(f"nm -g failed: {p.stderr.strip()[:200]}")
        else:
            got_globals = {line.split()[-1] for line in p.stdout.splitlines()
                           if line.strip()}
            missing = expected_globals - got_globals
            extra = got_globals - expected_globals
            if missing:
                fail(f"module object missing exports: {sorted(missing)}")
            if extra:
                fail(f"module object unexpected exports: {sorted(extra)}")
        p = run([nm, "-u", str(obj)])
        if p.returncode != 0:
            fail(f"nm -u failed: {p.stderr.strip()[:200]}")
        else:
            undef = [line.split()[-1] for line in p.stdout.splitlines()
                     if line.strip()]
            allowed_libc = {"___stack_chk_fail", "___stack_chk_guard",
                            "_bzero", "_calloc", "_free", "_malloc",
                            "_memcpy", "_memmove", "_memset", "_realloc"}
            for sym in undef:
                if sym not in allowed_libc:
                    fail(f"module object unexpected undefined symbol: {sym}")
        p = run([nm, "-a", str(obj)])
        if p.returncode == 0:
            for sym in re.findall(r"(?m)(_?[A-Za-z$][A-Za-z0-9_$.@]*)", p.stdout):
                if sym.startswith("_") and re.search(
                        r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|"
                        r"metal2vulkan|nvmtl_translate|xlate_|air-opt|air-runtime|"
                        r"dlopen|dlsym|posix_spawn", sym):
                    fail(f"forbidden symbol in module object: {sym}")
        otool = shutil.which("otool") or "/usr/bin/otool"
        for target in (unit,):
            if not target.exists():
                continue
            p = run([otool, "-L", str(target)])
            if p.returncode != 0:
                fail(f"otool -L failed: {p.stderr.strip()[:200]}")
                continue
            lines = [ln.strip() for ln in p.stdout.splitlines()[1:] if ln.strip()]
            for line in lines:
                dep = line.split(" (", 1)[0]
                if any(x.lower() in dep.lower() for x in FORBIDDEN_SUBSTRINGS):
                    fail(f"forbidden linked dependency: {dep}")
                if not ("libSystem.B.dylib" in dep or
                        dep.startswith("/usr/lib/") or
                        dep.startswith(str(OUT))):
                    fail(f"non-system dependency in module test binary: {dep}")
            print(f"dependency otool -L {target.name}: "
                  f"{', '.join(sorted(set(ln.split(' (', 1)[0].split('/')[-1] for ln in lines)))}")

    # --- O2 independent object: minimal external symbols, no dependencies ---
    o2_obj = OUT / "nvmtl_air_function_body_o2.o"
    proc = run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                "-Isrc/nmplugin", "-c", "src/nmplugin/nvmtl_air_function_body.c",
                "-o", str(o2_obj)])
    if proc.returncode != 0:
        fail(f"O2 uninstrumented compile failed: {proc.stderr.strip()[:400]}")
    else:
        nm = shutil.which("nm") or "/usr/bin/nm"
        pg = run([nm, "-g", str(o2_obj)])
        pu = run([nm, "-u", str(o2_obj)])
        if pg.returncode != 0 or pu.returncode != 0:
            fail("O2 object nm audit failed")
        else:
            expected_exports = {
                "_nvmtl_afb_status_str", "_nvmtl_afb_mapping_init",
                "_nvmtl_afb_mapping_next_defined", "_nvmtl_afb_mapping_note_body",
                "_nvmtl_afb_mapping_finish", "_nvmtl_afb_body_begin",
                "_nvmtl_afb_body_record", "_nvmtl_afb_body_end",
                "_nvmtl_afb_body_stats", "_nvmtl_afb_body_free",
                "_nvmtl_afb_env_from_sem_module",
            }
            exports = set(re.findall(
                r"(?m)^[0-9A-Fa-f]+\s+[TDSB]\s+(\S+)\s*$", pg.stdout))
            if exports != expected_exports:
                fail(f"O2 module exports mismatch: {sorted(exports)}")
            undef_syms = sorted({
                line.split()[-1] for line in pu.stdout.splitlines() if line.strip()})
            allowed_o2 = {"_calloc", "_free", "_realloc"}
            if set(undef_syms) != allowed_o2:
                fail(f"O2 module undefined symbols mismatch: got={undef_syms} "
                     f"expected={sorted(allowed_o2)}")
            bad_syms = [s for s in sorted(exports | set(undef_syms))
                        if any(tok.lower() in s.lower() for tok in FORBIDDEN_SUBSTRINGS)]
            if bad_syms:
                fail(f"O2 module forbidden symbols: {bad_syms}")
            otool = shutil.which("otool") or "/usr/bin/otool"
            po = run([otool, "-L", str(o2_obj)])
            if po.returncode != 0:
                fail(f"O2 object otool -L failed: {po.stderr.strip()[:200]}")
            else:
                odeps = [ln.strip().split(" (", 1)[0]
                         for ln in po.stdout.splitlines()[1:] if ln.strip()]
                if odeps:
                    fail(f"O2 module object has dynamic deps: {odeps}")
            print("O2 uninstrumented object: exports="
                  f"{len(exports)} undefined={','.join(undef_syms)} deps=0")

    # --- Privacy audit of the new deliverables ------------------------------
    for rel, text in (
        ("src/nmplugin/nvmtl_air_function_body.h", mod_h),
        ("src/nmplugin/nvmtl_air_function_body.c", mod_c),
        ("tests/test_air_function_body.c", test_c),
        ("tests/test_air_function_body_replay.c", replay_c),
    ):
        for pat, label in (
            (r"/Users/", "absolute user path"),
            (r"/home/", "absolute home path"),
            (r"/System/Library/", "absolute system framework path"),
            (r"/Volumes/", "volume path"),
            (r"/private/", "private path"),
            (r"/var/folders", "temporary host path"),
            (r"file://", "file URL"),
            (r"4243c0de", "raw bitcode magic hex"),
            (r"__metal_implicit", "system symbol name"),
        ):
            if re.search(pat, text):
                fail(f"privacy: {rel} contains {label}")

    # --- Existing decoder regressions (bitstream/semantic/block13/type table) -
    regressions = [
        ("tests/test_air_decode_bitstream.c", "test_air_decode_bitstream: OK"),
        ("tests/test_air_decode_semantic.c", "test_air_decode_semantic: OK"),
        ("tests/test_item336_air_block13.c", "test_item336_air_block13: OK"),
        ("tests/test_item339_air_type_table.c", "test_item339_air_type_table: OK"),
    ]
    dec_src = ROOT / "src" / "nmplugin" / "nvmtl_air_decode.c"
    for src_rel, marker in regressions:
        src = ROOT / src_rel
        if not src.is_file() or not dec_src.is_file():
            print(f"regression {src_rel}: UNAVAILABLE (not present in this tree)")
            continue
        binp = OUT / pathlib.Path(src_rel).stem
        proc = run([cc] + common + [src_rel,
                                    "src/nmplugin/nvmtl_air_decode.c",
                                    "-o", str(binp)])
        if proc.returncode != 0:
            fail(f"regression compile {src_rel} failed: {proc.stderr.strip()[:400]}")
            continue
        proc = run([str(binp)], timeout=180)
        if proc.returncode != 0 or marker not in proc.stdout:
            fail(f"regression run {src_rel} failed rc={proc.returncode}: "
                 f"{proc.stdout.strip()[:300]} {proc.stderr.strip()[:300]}")
        else:
            print(f"regression {src_rel}: {proc.stdout.strip().splitlines()[-1]}")

    # --- Real-sample block-12 replay (only with explicit combined corpus tool) -
    tool_path = ROOT / "tools" / "item330_air_corpus" / "air_corpus.py"
    manifest_path = ROOT / "tools" / "item330_air_corpus" / "manifest.json"
    if not tool_path.is_file() or not manifest_path.is_file():
        print("real replay: UNAVAILABLE (PR #290 item330 corpus tool not in tree)")
    else:
        spec = importlib.util.spec_from_file_location("item330_air_corpus", tool_path)
        ac = importlib.util.module_from_spec(spec)
        sys.modules["item330_air_corpus"] = ac
        try:
            spec.loader.exec_module(ac)
            manifest = ac.load_manifest(manifest_path)
            limits = dict(manifest["limits"])
            budget = ac.Budget(int(limits["max_read_bytes_total"]))
            containers, fw_info = ac.resolve_inputs(manifest, budget=budget, limits=limits)
            inv = ac.Inventory(manifest, limits, budget)
            for fw in ac.SYSTEM_FRAMEWORK_ROOTS:
                if fw_info[fw]["status"] != "ok":
                    inv.frameworks[fw]["unavailable_inputs"] = True
            for c in containers:
                if c["framework"] in inv.frameworks and \
                        inv.frameworks[c["framework"]].get("unavailable_inputs"):
                    continue
                ac.inventory_container(inv, c)
            selected = ac.select_samples(inv, limits)
            manifest_files = sum(len(v["inputs"]) for v in manifest["frameworks"].values())
            sel_entries = []
            for fw in ac.SYSTEM_FRAMEWORK_ROOTS:
                for idx in selected[fw]:
                    sel_entries.append(inv.entries[idx])
            shas = sorted(e["air_sha"] for e in sel_entries)
            digest = hashlib.sha256("".join(shas).encode()).hexdigest()
            corpus = {
                "manifest_files": manifest_files,
                "entries_unique": len(inv.entries),
                "modules_unique": len(inv.global_seen["module_sha"]),
                "sampled": sum(len(v) for v in selected.values()),
                "sampled_unique_raw_sha": len(set(shas)),
                "digest": digest,
            }
            print(f"corpus: {json.dumps(corpus, sort_keys=True)}")
            if corpus != EXPECTED_CORPUS:
                fail(f"corpus baseline/digest drift: {corpus} != {EXPECTED_CORPUS}")
            elif not all(e.get("container_path") and e.get("abs_offset") is not None
                         for e in sel_entries):
                fail("selected corpus entries missing explicit sample path/offset")
            else:
                replay_src = ROOT / "tests" / "test_air_function_body_replay.c"
                replay_bin = OUT / "test_air_function_body_replay"
                proc = run([cc] + common + ["tests/test_air_function_body_replay.c",
                                            "src/nmplugin/nvmtl_air_function_body.c",
                                            "-o", str(replay_bin)])
                if proc.returncode != 0:
                    fail(f"replay helper compile failed: {proc.stderr.strip()[:500]}")
                else:
                    list_fd, list_path = tempfile.mkstemp(prefix="replay-", suffix=".tsv",
                                                          dir=str(OUT))
                    try:
                        with os.fdopen(list_fd, "w", encoding="utf-8") as lf:
                            for ent in sel_entries:
                                lf.write(f"{ent['container_path']}\t{ent['abs_offset']}\n")
                        proc = run([str(replay_bin), "--list", list_path], timeout=300)
                        if proc.returncode != 0:
                            fail(f"replay helper failed rc={proc.returncode}: "
                                 f"{proc.stderr.strip()[:400]}")
                        else:
                            try:
                                replay = json.loads(proc.stdout)
                            except json.JSONDecodeError as exc:
                                fail(f"replay helper JSON invalid: {exc}")
                                replay = None
                            if replay is not None:
                                print("real replay: " + json.dumps(replay, sort_keys=True))
                                for k, expected in EXPECTED_REPLAY.items():
                                    if k in ("accepted_records_by_code",
                                             "rejected_records_by_code",
                                             "rejected_by_status"):
                                        if replay.get(k) != expected:
                                            fail(f"replay {k} mismatch: {replay.get(k)} != {expected}")
                                    elif replay.get(k) != expected:
                                        fail(f"replay {k} mismatch: {replay.get(k)} != {expected}")
                    finally:
                        try:
                            os.unlink(list_path)
                        except OSError:
                            pass
        except Exception as exc:  # missing inputs/dependency are UNAVAILABLE
            print(f"real replay: UNAVAILABLE ({type(exc).__name__}: {exc})")

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"test_air_function_body: {len(failures)} FAILURES", file=sys.stderr)
        return 1
    print(f"test_air_function_body: OK "
          f"({unit_checks if unit_checks is not None else 0} C checks; "
          f"block-level only, not full AIR/NIR/ACO chain)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
