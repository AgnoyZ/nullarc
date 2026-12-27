#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""AIR PARAMATTR (blocks 9/10) attribute parsing audit and regressions.

Builds and runs the own hand-authored attribute fixtures (normal plus
AddressSanitizer/UBSan, and the platform leaks tool when available), the
existing pure-C decoder bitstream/semantic regressions, audits decoder source
and symbol boundaries, and runs a privacy audit of committed deliverables.
CPU-only, offline.
"""
from __future__ import annotations

import os
import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "build" / "paramattr" / "audit"
CC = os.environ.get("CC", "cc")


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

    dec_c = read("src/nmplugin/nvmtl_air_decode.c")
    dec_h = read("src/nmplugin/nvmtl_air_decode.h")

    # --- Decoder source contract / dependency boundary ----------------------
    for tok in (
        "NV_BLOCK_PARAMATTR           9u",
        "NV_BLOCK_PARAMATTR_GROUP     10u",
        "NV_PARAMATTR_CODE_ENTRY_OLD  1u",
        "NV_PARAMATTR_CODE_ENTRY      2u",
        "NV_PARAMATTR_GRP_CODE_ENTRY  3u",
        "NV_ATTR_TAG_ENUM             0u",
        "NV_ATTR_TAG_INT              1u",
        "NV_ATTR_TAG_STRING           3u",
        "NV_ATTR_TAG_STRING_VALUE     4u",
        "nv_record_operand_limit",
        "nv_sem_validate_attr_tokens",
        "nv_sem_paramattr_group_record",
        "nv_sem_paramattr_list_record",
        "nv_sem_validate_attributes",
        "attr_group_defined",
        "attr_lists[",
    ):
        if tok not in dec_c:
            fail(f"decoder source missing token: {tok!r}")
    for tok in (
        "NVMTL_AIR_DECODE_MAX_RECORD_OPERANDS    64u",
        "NVMTL_AIR_SEM_MAX_ATTR_GROUPS      128u",
        "NVMTL_AIR_SEM_MAX_ATTR_LISTS       128u",
        "NVMTL_AIR_SEM_MAX_ATTR_LIST        32u",
        "NVMTL_AIR_SEM_MAX_ATTR_GROUP_ATTRS 32u",
        "NVMTL_AIR_SEM_MAX_ATTR_INDEX       64u",
        "NVMTL_AIR_SEM_MAX_ATTR_STRING      64u",
        "NVMTL_AIR_SEM_MAX_ATTR_RECORD_OPERANDS 512u",
    ):
        if tok not in dec_h:
            fail(f"decoder header missing token: {tok!r}")
    # The generic record-operand gate must stay at 64 for non-attribute blocks.
    if "NVMTL_AIR_DECODE_MAX_RECORD_OPERANDS    512u" in dec_h:
        fail("generic record operand limit must not be widened globally")
    for name, text in (("nvmtl_air_decode.c", dec_c), ("nvmtl_air_decode.h", dec_h)):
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
            ("dlfcn include", r'#\s*include\s*<dlfcn\.h>'),
            ("spawn include", r'#\s*include\s*<spawn\.h>'),
        ):
            if re.search(pat, text):
                fail(f"{name} must not contain {bad}")
        for needle in ("libLLVM", "air-opt", "libvulkan", "libnvmtl_translate",
                       "nvmtl_cache_"):
            if needle in text:
                fail(f"{name} must not contain forbidden string {needle!r}")

    OUT.mkdir(parents=True, exist_ok=True)
    cc = shutil.which(CC) or CC
    common = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
              "-Isrc/nmplugin"]
    cases = [
        ("tests/test_air_decode_paramattr.c",
         "test_air_decode_paramattr", "test_air_decode_paramattr: OK"),
        ("tests/test_air_decode_semantic.c",
         "test_air_decode_semantic", "test_air_decode_semantic: OK"),
        ("tests/test_air_decode_bitstream.c",
         "test_air_decode_bitstream", "test_air_decode_bitstream: OK"),
    ]
    for src, name, marker in cases:
        binp = OUT / name
        proc = run([cc] + common + [src, "src/nmplugin/nvmtl_air_decode.c",
                                    "-o", str(binp)])
        if proc.returncode != 0:
            fail(f"compile {src} failed: {proc.stderr.strip()[:400]}")
            continue
        proc = run([str(binp)], timeout=120)
        if proc.returncode != 0 or marker not in proc.stdout:
            fail(f"run {name} failed rc={proc.returncode}: "
                 f"{proc.stdout.strip()[:300]} {proc.stderr.strip()[:300]}")

    # --- Sanitizers and platform leak tool ----------------------------------
    asan_bin = OUT / "test_air_decode_paramattr_asan"
    proc = run([cc] + common +
               ["-O0", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-fno-omit-frame-pointer",
                "tests/test_air_decode_paramattr.c",
                "src/nmplugin/nvmtl_air_decode.c", "-o", str(asan_bin)])
    if proc.returncode != 0:
        fail(f"sanitizer compile failed: {proc.stderr.strip()[:400]}")
    else:
        proc = run([str(asan_bin)], timeout=180,
                   env={"ASAN_OPTIONS": "detect_leaks=0",
                        "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})
        if proc.returncode != 0 or "test_air_decode_paramattr: OK" not in proc.stdout:
            fail(f"sanitizer run failed rc={proc.returncode}: "
                 f"{proc.stdout.strip()[:300]} {proc.stderr.strip()[:500]}")
    leaks = shutil.which("leaks")
    if leaks:
        proc = run([leaks, "--atExit", "--", str(OUT / "test_air_decode_paramattr")],
                   timeout=180)
        if proc.returncode != 0 or "0 leaks for 0 total leaked bytes" not in proc.stdout:
            fail(f"leaks check failed/reported leak: rc={proc.returncode} "
                 f"{proc.stdout[-400:]} {proc.stderr[-200:]}")

    # --- Decoder object symbol audit ----------------------------------------
    obj = OUT / "nvmtl_air_decode.o"
    proc = run([cc] + common + ["-c", "src/nmplugin/nvmtl_air_decode.c",
                                "-o", str(obj)])
    if proc.returncode != 0:
        fail(f"compile decoder object failed: {proc.stderr.strip()[:300]}")
    else:
        nm = shutil.which("nm") or "/usr/bin/nm"
        for args, label in ((["-g", str(obj)], "nm -g"), (["-u", str(obj)], "nm -u")):
            p = run([nm] + args)
            if p.returncode != 0:
                fail(f"{label} failed: {p.stderr.strip()[:200]}")
                continue
            for sym in re.findall(r"(?m)(_?[A-Za-z$][A-Za-z0-9_$.@]*)", p.stdout):
                if sym.startswith("_") and re.search(
                        r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|"
                        r"nvmtl_translate|xlate_|dlopen|dlsym|posix_spawn|air-opt",
                        sym):
                    fail(f"{label}: forbidden symbol in decoder object: {sym}")
            if label == "nm -g":
                for sym in ("_nvmtl_air_decode_scan", "_nvmtl_air_decode_status_str",
                            "_nvmtl_air_decode_semantic", "_nvmtl_air_decode_semantic_ex",
                            "_nvmtl_air_decode_to_text"):
                    if sym not in p.stdout:
                        fail(f"decoder object missing expected symbol: {sym}")
    otool = shutil.which("otool") or "/usr/bin/otool"
    p = run([otool, "-L", str(obj)]) if obj.exists() else None
    if p is not None and p.returncode == 0:
        for line in p.stdout.splitlines()[1:]:
            dep = line.strip().split(" (", 1)[0]
            if dep and ("libLLVM" in dep or "vulkan" in dep.lower() or
                        "metal2vulkan" in dep.lower() or "radeon" in dep.lower()):
                fail(f"forbidden object dependency: {dep}")

    # --- Privacy audit of committed deliverables ----------------------------
    deliverables = [
        "tests/test_air_decode_paramattr.c",
        "src/nmplugin/nvmtl_air_decode.c",
        "src/nmplugin/nvmtl_air_decode.h",
    ]
    forbidden_text_patterns = [
        (r"/Users/", "absolute user path"),
        (r"/home/", "absolute home path"),
        (r"/System/Library/", "absolute system framework path"),
        (r"/Volumes/", "volume path"),
        (r"/private/", "private path"),
        (r"/var/folders", "temporary host path"),
        (r"file://", "file URL"),
        (r"4243c0de", "raw bitcode magic hex"),
    ]
    for rel in deliverables:
        text = read(rel)
        for pat, label in forbidden_text_patterns:
            if re.search(pat, text):
                fail(f"privacy: {rel} contains {label}")

    if failures:
        for msg in failures:
            print(f"FAIL: {msg}", file=sys.stderr)
        print(f"test_air_decode_paramattr.py: {len(failures)} violation(s)",
              file=sys.stderr)
        return 1
    print("test_air_decode_paramattr.py: OK (own PARAMATTR fixtures normal + "
          "AddressSanitizer/UBSan + leaks, decoder bitstream/semantic "
          "regressions, source/symbol dependency audit, privacy audit; "
          "strictly CPU-only offline)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
