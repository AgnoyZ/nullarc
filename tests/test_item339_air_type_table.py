#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 339 AIR TYPE_BLOCK table audit and regressions (CPU-only, offline).

Builds and runs the own hand-authored type-table fixtures (normal plus
AddressSanitizer/UBSan, and the platform leaks tool when available), the
existing pure-C decoder bitstream/semantic regressions, audits decoder source
and symbol boundaries, and checks the committed summary/privacy invariants.
"""
from __future__ import annotations

import json
import os
import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "build" / "item339" / "audit"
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

    # --- Decoder source contract / dependency boundary ---------------------
    for tok in (
        "NV_TYPE_CODE_POINTER         8u",
        "NV_TYPE_CODE_STRUCT_ANON     18u",
        "NV_TYPE_CODE_STRUCT_NAME     19u",
        "NV_TYPE_CODE_STRUCT_NAMED    20u",
        "nv_sem_defer_type",
        "nv_sem_check_type_deferred",
        "nv_sem_type_kind_is_value",
    ):
        if tok not in dec_c:
            fail(f"decoder source missing token: {tok!r}")
    for tok in (
        "NVMTL_AIR_SEM_MAX_TYPES          512u",
        "NVMTL_AIR_SEM_MAX_TYPE_PARAMS    48u",
        "NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS 56u",
        "NVMTL_AIR_SEM_MAX_ARRAY_ELEMENTS 65536u",
        "NVMTL_AIR_SEM_MAX_STRUCT_NAME    56u",
        "NVMTL_AIR_SEM_TYPE_STRUCT",
        "NVMTL_AIR_SEM_TYPE_ARRAY",
        "NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS",
        "field_types",
        "pointee_type",
        "array_len",
    ):
        if tok not in dec_h:
            fail(f"decoder header missing token: {tok!r}")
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
        ("tests/test_item339_air_type_table.c",
         "test_item339_air_type_table", "test_item339_air_type_table: OK"),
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
    asan_bin = OUT / "test_item339_air_type_table_asan"
    proc = run([cc] + common +
               ["-O0", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-fno-omit-frame-pointer",
                "tests/test_item339_air_type_table.c",
                "src/nmplugin/nvmtl_air_decode.c", "-o", str(asan_bin)])
    if proc.returncode != 0:
        fail(f"sanitizer compile failed: {proc.stderr.strip()[:400]}")
    else:
        proc = run([str(asan_bin)], timeout=180,
                   env={"ASAN_OPTIONS": "detect_leaks=0",
                        "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})
        if proc.returncode != 0 or "test_item339_air_type_table: OK" not in proc.stdout:
            fail(f"sanitizer run failed rc={proc.returncode}: "
                 f"{proc.stdout.strip()[:300]} {proc.stderr.strip()[:500]}")
    leaks = shutil.which("leaks")
    if leaks:
        proc = run([leaks, "--atExit", "--", str(OUT / "test_item339_air_type_table")],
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

    # --- Sanitized summary and privacy audit --------------------------------
    deliverables = [
        "tests/test_item339_air_type_table.c",
        "docs/item339-air-type-table.md",
        "docs/item339-air-type-table-summary.json",
    ]
    forbidden_text_patterns = [
        (r"/" + "Users" + "/", "absolute user path"),
        (r"/" + "home" + "/", "absolute home path"),
        (r"/" + "System/Library" + "/", "absolute system framework path"),
        (r"/" + "Volumes" + "/", "volume path"),
        (r"/" + "private" + "/", "private path"),
        (r"/" + "var/folders", "temporary host path"),
        ("file:" + "//", "file URL"),
        ("4243" + "c0de", "raw bitcode magic hex"),
        (r"__metal_implicit", "system symbol name"),
        (r"\bCI_FILTERS\b", "system entry name"),
    ]
    for rel in deliverables:
        text = read(rel)
        for pat, label in forbidden_text_patterns:
            if re.search(pat, text):
                fail(f"privacy: {rel} contains {label}")
    summary = json.loads(read("docs/item339-air-type-table-summary.json"))
    if summary.get("schema") != "nullarc-item339-air-type-table/1":
        fail("unexpected summary schema")
    base = summary.get("baseline", {})
    if base.get("origin_main_commit") != "769f306126d93dc6fd77d1202364804fdb2b4ce7":
        fail("summary origin/main mismatch")
    if base.get("item336_commit") != "576a72e48f2e2d2487ac34d4eb9f83ec3c1013a1":
        fail("summary item336 dependency commit mismatch")
    if base.get("item330_commit") != "97ffc64f3c03ccdbbf5fc467625961ade77c1284":
        fail("summary item330 dependency commit mismatch")
    if base.get("manifest_files") != 19:
        fail("summary manifest file count mismatch")
    sample = summary.get("sample", {})
    if sample.get("sampled_entries") != 187 or sample.get("sampled_unique_raw_air_sha256") != 187:
        fail("summary sample denominator mismatch")
    if sample.get("sampled_raw_air_sha256_digest") != \
       "323640d96cc64fe1b2d9dc8239e3217ce1bbe91b1fc330066354112ac4f21c5b":
        fail("summary sampled AIR digest mismatch")
    st = summary.get("stage_comparison", {})
    before = st.get("before", {}).get("air_decode", {})
    after = st.get("after", {}).get("air_decode", {})
    if before.get("failure_reasons") != {
        "decode_semantic_limit:block=17:record=1": 181,
        "decode_unsupported_semantic:block=17:record=18": 3,
        "decode_unsupported_semantic:block=17:record=8": 3,
    }:
        fail("summary before first-error distribution mismatch")
    if after.get("success") != 0 or after.get("failure") != 187 or \
       after.get("failure_reasons") != {
           "decode_unsupported_semantic:block=17:record=6": 81,
           "decode_unsupported_semantic:block=17:record=10": 72,
           "decode_unsupported_semantic:block=17:record=16": 34,
       }:
        fail("summary after first-error distribution mismatch")
    if after.get("failure_reasons") == {"decode_unsupported_block:block=10": 187}:
        fail("summary old block=10 distribution must be rejected")
    for stage in ("nir", "aco_isa"):
        for when in ("before", "after"):
            x = st[when][stage]
            if x.get("attempted") != 0 or x.get("success_rate") is not None or \
               x.get("status") != "not_attempted":
                fail(f"summary {when} {stage} must stay not_attempted/null rate")
    deps = summary.get("dependency_evidence", {})
    for key in ("metal2vulkan", "vulkan_turnip_radv_runtime", "libllvm"):
        d = deps.get(key, {})
        if d.get("dependency_matches") != 0 or not d.get("ok"):
            fail(f"summary dependency evidence not clean for {key}")

    if failures:
        for msg in failures:
            print(f"FAIL: {msg}", file=sys.stderr)
        print(f"test_item339_air_type_table.py: {len(failures)} violation(s)",
              file=sys.stderr)
        return 1
    print("test_item339_air_type_table.py: OK (own fixtures normal + "
          "AddressSanitizer/UBSan + leaks, decoder bitstream/semantic "
          "regressions, source/symbol dependency audit, sanitized summary + "
          "privacy audit; strictly CPU-only offline)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
