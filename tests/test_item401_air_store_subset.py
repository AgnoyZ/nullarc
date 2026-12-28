#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 401 bounded STORE-subset assessment audit over the Item 398 baseline.

Runs tests/test_item401_air_store_subset.c in normal, AddressSanitizer/UBSan,
allocation-hook and allocation-hook-sanitizer modes; checks platform leaks;
audits the decoder source boundary (global/alias STORE refusal retained, no
new execution permission, preserved budgets/ABI/single finalize); runs the
repository privacy audit. CPU-only, offline, single-threaded, nice 15.
No GPU or hardware claim.
"""
from __future__ import annotations

import hashlib
import os
import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "build" / "item414" / "audit"
CC = os.environ.get("CC", "cc")


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def run(cmd, cwd=ROOT, timeout=300, env=None):
    e = os.environ.copy()
    if env:
        e.update(env)
    return subprocess.run([str(c) for c in cmd], cwd=str(cwd), text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          timeout=timeout, env=e, errors="replace")


def main() -> int:
    try:
        os.nice(15)
    except OSError:
        pass
    failures: list[str] = []
    checks = None
    alloc_checks = None

    def fail(msg: str) -> None:
        failures.append(msg)

    dec_c = read("src/nmplugin/nvmtl_air_decode.c")
    dec_h = read("src/nmplugin/nvmtl_air_decode.h")
    for tok in (
        "NV_FUNC_CODE_INST_STORE      44u",
        "static int nv_sem_inst_store(",
        "static int nv_sem_global_mem_ref_ok(",
        "if (is_store) return 0;",
        "ptr.kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR",
        "Address space 2 is constant/read-only",
        "FLOAT_VECTOR alone never enables buffer-pointer STOREs.",
        "NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
        "static int nv_sem_validate_cfg(",
        "static int nv_sem_finalize(nv_state_t *s)",
        "#define NVMTL_AIR_SEM_MAX_BLOCKS         8u",
        "#define NVMTL_AIR_SEM_MAX_INSTRS         16u",
        "#define NVMTL_AIR_SEM_MAX_CONSTANTS      256u",
        "#define NVMTL_AIR_SEM_MAX_VALUES         (",
        "#define NVMTL_AIR_SEM_MAX_FUNC_CONSTANTS 16u",
        "#define NVMTL_AIR_SEM_MAX_MODULE_BYTES   (1280u * 1024u)",
        "NV_FUNC_CODE_INST_EXTRACTELT 6u",
        "NVMTL_AIR_SEM_INST_EXTRACTELT 9u",
    ):
        if tok not in dec_c + dec_h:
            fail(f"decoder missing Item 401 boundary token: {tok!r}")
    if "if (is_store && g->is_constant)" in dec_c:
        fail("decoder infers STORE legality from is_constant")
    if dec_c.count("static int nv_sem_finalize(nv_state_t *s)") != 1:
        fail("decoder must retain the single unchanged finalize entry point")
    for tok in ("#define NVMTL_AIR_SEM_INST_INSERTVALUE 8u",
                "#define NVMTL_AIR_SEM_INST_EXTRACTELT 9u"):
        if tok not in dec_c + dec_h:
            fail(f"decoder missing merged Item 392/402 numbering token: {tok!r}")
    for bad_tok in ("#define NVMTL_AIR_SEM_INST_EXTRACTELT 8u",
                    "#define NVMTL_AIR_SEM_INST_INSERTVALUE 9u",
                    "#define NVMTL_AIR_SEM_INST_INSERTVALUE 10u",
                    "#define NVMTL_AIR_SEM_INST_INSERTVALUE 11u",
                    "#define NVMTL_AIR_SEM_INST_LSHR 8u",
                    "#define NVMTL_AIR_SEM_INST_LSHR 9u",
                    "#define NVMTL_AIR_SEM_INST_AND  8u",
                    "#define NVMTL_AIR_SEM_INST_AND  9u"):
        if bad_tok in dec_c + dec_h:
            fail(f"decoder conflicting internal numbering token: {bad_tok!r}")
    for needle in ("cece5565", "87136", "52552", "RenderBox", "block=15:record=5",
                   "block=12:record=1", "ba3aeebf074a2cd2",
                   "323640d96cc64fe1"):
        if needle in dec_c:
            fail(f"decoder contains sample-specific/suspicious literal: {needle!r}")
    for name, text in (("nvmtl_air_decode.c", dec_c),
                       ("nvmtl_air_decode.h", dec_h)):
        for bad, pat in (
            ("dlopen call", r"\bdlopen\s*\("),
            ("dlsym call", r"\bdlsym\s*\("),
            ("posix_spawn call", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
            ("popen/system call", r"\b(?:popen|system)\s*\("),
            ("getenv call", r"\bgetenv\s*\("),
            ("setenv call", r"\bsetenv\s*\("),
            ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
            ("Vulkan include", r'#\s*include\s*[<"]vulkan'),
            ("dlfcn include", r'#\s*include\s*<dlfcn\.h'),
        ):
            if re.search(pat, text):
                fail(f"{name} must not contain {bad}")
        for needle in ("libLLVM", "air-opt", "libvulkan", "libnvmtl_translate"):
            if needle in text:
                fail(f"{name} must not contain forbidden string {needle!r}")

    OUT.mkdir(parents=True, exist_ok=True)
    cc = shutil.which(CC) or CC
    common = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
              "-Isrc/nmplugin"]
    src = "tests/test_item401_air_store_subset.c"
    name = "test_item401_air_store_subset"
    asan = ["-O0", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-fno-omit-frame-pointer"]
    asan_env = {"ASAN_OPTIONS": "detect_leaks=0",
                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}

    for extra, defs, outname, label, env in (
        ([], [], name, "normal", None),
        (asan, ["-DITEM401_SANITIZER=1"], name + "_asan", "sanitizer", asan_env),
    ):
        binp = OUT / outname
        proc = run([cc] + common + extra + defs + [
            src, "src/nmplugin/nvmtl_air_decode.c",
            "src/nmplugin/nvmtl_air_constants.c", "-o", str(binp)])
        if proc.returncode != 0:
            fail(f"{label} compile failed: {proc.stderr.strip()[:800]}")
            continue
        proc = run([str(binp)], timeout=240, env=env)
        if proc.returncode != 0 or "test_item401_air_store_subset: OK" not in proc.stdout:
            fail(f"{label} run failed rc={proc.returncode}: "
                 f"{proc.stdout.strip()[-500:]} {proc.stderr.strip()[-800:]}")
        else:
            m = re.search(r"\((\d+) checks", proc.stdout)
            if m and label == "normal":
                checks = int(m.group(1))
            print(f"{label}: {proc.stdout.strip()}")

    for extra, defs, outname, label, env in (
        ([], [], name + "_alloc", "alloc-hook", None),
        (asan, ["-DITEM401_SANITIZER=1"], name + "_alloc_asan",
         "alloc-hook-sanitizer", asan_env),
    ):
        decobj = OUT / (outname + "_dec.o")
        cstobj = OUT / (outname + "_consts.o")
        tobj = OUT / (outname + "_test.o")
        binp = OUT / outname
        proc = run([cc] + common + extra +
                   ["-Dcalloc=item401_test_calloc", "-Dfree=item401_test_free",
                    "-c", "src/nmplugin/nvmtl_air_decode.c", "-o", str(decobj)])
        if proc.returncode != 0:
            fail(f"{label} decoder hook compile failed: {proc.stderr.strip()[:400]}")
            continue
        proc = run([cc] + common + extra +
                   ["-c", "src/nmplugin/nvmtl_air_constants.c", "-o", str(cstobj)])
        if proc.returncode != 0:
            fail(f"{label} constants compile failed: {proc.stderr.strip()[:400]}")
            continue
        proc = run([cc] + common + extra + defs +
                   ["-DITEM401_ALLOC_HOOK=1", "-c", src, "-o", str(tobj)])
        if proc.returncode != 0:
            fail(f"{label} test hook compile failed: {proc.stderr.strip()[:400]}")
            continue
        proc = run([cc] + extra + [str(tobj), str(decobj), str(cstobj),
                                   "-o", str(binp)])
        if proc.returncode != 0:
            fail(f"{label} link failed: {proc.stderr.strip()[:400]}")
            continue
        proc = run([str(binp)], timeout=240, env=env)
        if proc.returncode != 0 or "alloc hook: OK" not in proc.stdout:
            fail(f"{label} run failed rc={proc.returncode}: "
                 f"{proc.stdout.strip()[-500:]} {proc.stderr.strip()[-800:]}")
        else:
            m = re.search(r"\((\d+) checks", proc.stdout)
            if m and label == "alloc-hook":
                alloc_checks = int(m.group(1))
            print(f"{label}: {proc.stdout.strip()}")

    leaks = shutil.which("leaks")
    if leaks:
        for binp in (OUT / name, OUT / (name + "_alloc")):
            if not binp.is_file():
                continue
            proc = run([leaks, "--atExit", "--", str(binp)], timeout=240)
            if proc.returncode != 0 or "0 leaks for 0 total leaked bytes" not in proc.stdout:
                fail(f"leaks check failed/reported leak for {binp.name}: "
                     f"rc={proc.returncode} {proc.stdout[-400:]}")
            else:
                print(f"leaks {binp.name}: 0 leaks for 0 total leaked bytes")
    else:
        fail("leaks tool unavailable")

    files = ["src/nmplugin/nvmtl_air_decode.c",
             "src/nmplugin/nvmtl_air_decode.h",
             "tests/test_item401_air_store_subset.c",
             "tests/test_item401_air_store_subset.py"]
    proc = run(["python3", "-B", ".github/scripts/privacy_audit.py",
                "--repo-root", str(ROOT), "--files", *files])
    if proc.returncode != 0:
        fail(f"privacy_audit failed: "
             f"{(proc.stdout.strip() or proc.stderr.strip())[:400]}")

    if failures:
        for msg in failures:
            print(f"FAIL: {msg}", file=sys.stderr)
        print(f"test_item401_air_store_subset.py: "
              f"{len(failures)} violation(s)", file=sys.stderr)
        return 1
    print(f"test_item401_air_store_subset.py: OK ({checks} checks normal + "
          f"{alloc_checks} alloc-hook; AddressSanitizer/UBSan + leaks; "
          "Item 401 STORE rejection policy ported onto the merged Item 402/409 "
          "base (GLOBALVAR/alias writes refused; non-global writable proofs "
          "absent; no new execution permission); preserved BR=6/CBR=7/"
          "INSERTVALUE=8/EXTRACTELT=9 numbering; existing legal BUFFER_OPS/"
          "global-LOAD accesses; CPU-only offline)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
