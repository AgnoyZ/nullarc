#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 336 own regression, decoder audit and privacy check (CPU-only, offline).

Builds and runs the own hand-authored AIR container-block fixtures and the
existing decoder C regressions into ignored build/item336/, audits the decoder
source/symbol boundaries and checks that committed deliverables contain only
own code/fixtures and sanitized statistics.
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
OUT = ROOT / "build" / "item336" / "audit"
CC = os.environ.get("CC", "cc")


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def run(cmd: list[str], timeout: int = 120) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, cwd=ROOT, text=True, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, timeout=timeout)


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

    # --- Strict pure-C decoder source audit ---
    for tok in (
        "NV_BLOCK_IDENTIFICATION      13u",
        "NV_IDENT_CODE_STRING         1u",
        "NV_IDENT_CODE_EPOCH          2u",
        "NV_BLOCK_SYMTAB              25u",
        "NV_BLOCK_SYNC_SCOPE_NAMES    26u",
        "nv_sem_ident_record",
        "nv_sem_symtab_record",
        "nv_sem_sync_scope_record",
        "nv_sem_block_allowed",
        "nv_sem_enter_block",
        "nv_sem_exit_block",
        "nv_sem_handle_record",
    ):
        if tok not in dec_c:
            fail(f"decoder source missing token: {tok!r}")
    for tok in (
        "IDENTIFICATION_BLOCK",
        "SYMTAB_BLOCK",
        "SYNC_SCOPE_NAMES_BLOCK",
        "Supported AIR semantic records: none yet",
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
            ("dlfcn include", r'#\s*include\s*[<"]dlfcn\.h'),
            ("spawn include", r'#\s*include\s*[<"]spawn\.h'),
        ):
            if re.search(pat, text):
                fail(f"{name} must not contain {bad}")
        for needle in ("libLLVM", "air-opt", "libvulkan", "libnvmtl_translate",
                       "nvmtl_cache_"):
            if needle in text:
                fail(f"{name} must not contain forbidden string {needle!r}")

    # --- Compile and run own + existing decoder regressions ---
    OUT.mkdir(parents=True, exist_ok=True)
    cc = shutil.which(CC) or CC
    common = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
              "-Isrc/nmplugin"]
    cases = [
        ("tests/test_item336_air_block13.c",
         "test_item336_air_block13", "test_item336_air_block13: OK"),
        ("tests/test_air_decode_semantic.c",
         "test_air_decode_semantic", "test_air_decode_semantic: OK"),
        ("tests/test_air_decode_bitstream.c",
         "test_air_decode_bitstream", "test_air_decode_bitstream: OK"),
    ]
    for src, name, marker in cases:
        binp = OUT / name
        proc = run([cc] + common + [src, "src/nmplugin/nvmtl_air_decode.c", "-o", str(binp)])
        if proc.returncode != 0:
            fail(f"compile {src} failed: {proc.stderr.strip()[:400]}")
            continue
        proc = run([str(binp)], timeout=60)
        if proc.returncode != 0 or marker not in proc.stdout:
            fail(f"run {name} failed rc={proc.returncode}: {proc.stdout.strip()[:300]} {proc.stderr.strip()[:300]}")

    # --- Decoder object symbol audit ---
    obj = OUT / "nvmtl_air_decode.o"
    proc = run([cc] + common + ["-c", "src/nmplugin/nvmtl_air_decode.c", "-o", str(obj)])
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
                        r"nvmtl_translate|xlate_|dlopen|dlsym|posix_spawn|air-opt", sym):
                    fail(f"{label}: forbidden symbol in decoder object: {sym}")
            if label == "nm -g":
                for sym in ("_nvmtl_air_decode_scan", "_nvmtl_air_decode_status_str",
                            "_nvmtl_air_decode_semantic", "_nvmtl_air_decode_to_text"):
                    if sym not in p.stdout:
                        fail(f"decoder object missing expected symbol: {sym}")

    # --- Sanitized summary and privacy audit ---
    deliverables = [
        "tests/test_item336_air_block13.c",
        "docs/item336-air-block13.md",
        "docs/item336-air-block13-summary.json",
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
        (r"__metal_implicit", "system symbol name"),
        (r"\bCI_FILTERS\b", "system entry name"),
    ]
    for rel in deliverables:
        text = read(rel)
        for pat, label in forbidden_text_patterns:
            if re.search(pat, text):
                fail(f"privacy: {rel} contains {label}")
    summary = json.loads(read("docs/item336-air-block13-summary.json"))
    if summary.get("schema") != "nullarc-item336-air-block13/1":
        fail("unexpected summary schema")
    if summary.get("baseline", {}).get("prerequisite_commit") != "97ffc64f":
        fail("summary missing PR #290 prerequisite commit")
    sample = summary.get("sample", {})
    if sample.get("sampled_entries") != 187 or sample.get("sampled_unique_raw_air_sha256") != 187:
        fail("summary sample denominator mismatch")
    if summary.get("baseline", {}).get("manifest_files") != 19:
        fail("summary manifest file count mismatch")
    cmp_ = summary.get("stage_comparison", {})
    before = cmp_.get("before", {}).get("air_decode", {})
    after = cmp_.get("after", {}).get("air_decode", {})
    if before.get("failure_reasons") != {"decode_unsupported_block:block=13": 187}:
        fail("summary before first-error distribution mismatch")
    if after.get("success") != 0 or after.get("failure") != 187 or \
       sum(after.get("failure_reasons", {}).values()) != 187 or \
       any("block=13" in k for k in after.get("failure_reasons", {})):
        fail("summary after first-error distribution mismatch")
    for stage in ("nir", "aco_isa"):
        for when in ("before", "after"):
            st = cmp_[when][stage]
            if st.get("attempted") != 0 or st.get("success_rate") is not None or \
               st.get("status") != "not_attempted":
                fail(f"summary {when} {stage} must be not_attempted with null rate")
    cs = summary.get("container_structure", {})
    ident = cs.get("identification_block_13", {})
    if ident.get("parent") != "top_level" or ident.get("position_index") != 0 or \
       ident.get("count_per_entry") != {"1": 187} or \
       ident.get("record_sequence") != [1, 2]:
        fail("summary identification block observations mismatch")
    ev = summary.get("dependency_evidence", {})
    for key in ("metal2vulkan", "vulkan_turnip_radv_runtime", "libllvm"):
        if ev.get(key, {}).get("dependency_matches") != 0:
            fail(f"summary dependency evidence non-zero for {key}")
    if ev.get("forbidden_dependency_matches_total") != 0 or \
       ev.get("forbidden_undefined_matches_total") != 0 or \
       ev.get("probe_runtime_forbidden_calls") != 0 or \
       ev.get("probe_runtime_dlopen_bad") != 0:
        fail("summary forbidden dependency/runtime counters must be zero")
    for kind, art in ev.get("artifacts", {}).items():
        if not art.get("audit_ok") or not art.get("dependencies_system_only"):
            fail(f"summary artifact audit not clean: {kind}")

    if failures:
        for msg in failures:
            print(f"FAIL: {msg}", file=sys.stderr)
        print(f"test_item336_air_block13.py: {len(failures)} violation(s)",
              file=sys.stderr)
        return 1
    print("test_item336_air_block13.py: OK (own fixtures + existing decoder C tests, "
          "decoder symbol/dependency audit, sanitized summary + privacy audit; "
          "strictly CPU-only offline)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
