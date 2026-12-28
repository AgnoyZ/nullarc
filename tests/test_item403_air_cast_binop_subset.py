#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 403 bounded FLOAT_VECTOR CAST TRUNC / BINOP LSHR+AND subset audit over the Item 401 baseline.

Runs tests/test_item403_air_cast_binop_subset.c in normal, AddressSanitizer/UBSan,
allocation-hook and allocation-hook-sanitizer modes; checks platform leaks;
audits the decoder source boundary (no sample-specific hardcoding; preserved
Item 378/381/382 budgets/boundaries: 624 shared values, module 256 constants,
per-function 16 local constants, 255/1024 node operands/pool, 1280 KiB module
ceiling, 8-block limit, unchanged public ABI layout, single finalize entry);
runs the repository privacy audit. CPU-only, offline, single-threaded, nice 15.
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
        "#define NV_FUNC_CODE_INST_BR         11u",
        "NVMTL_AIR_SEM_INST_BR",
        "NVMTL_AIR_SEM_INST_CBR",
        "#define NVMTL_AIR_SEM_MAX_BLOCKS         8u",
        "static int nv_sem_inst_br(",
        "static int nv_sem_validate_cfg(",
        "nv_sem_inst_append_raw",
        "sem->cfg_block_index++",
        "sem->cfg_terminators++",
        "if (rec->ops[0] > NVMTL_AIR_SEM_MAX_BLOCKS)",
        "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC",
        "NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE",
    ):
        if tok not in dec_c + dec_h:
            fail(f"decoder missing Item 382 CFG token: {tok!r}")
    for tok in (
        "NV_SEM_GLOBAL_MEM_ADDRSPACE",
        "nv_sem_global_mem_type_ok",
        "nv_sem_global_mem_ref_ok",
        "nv_sem_resolve_mem_operand",
        "nv_sem_mod_find_pointer_type",
        "nv_sem_global_alias_ok",
        "nv_sem_global_initializer_ok",
        "if (is_store) return 0;",
        "Address space 2 is constant/read-only",
        "FLOAT_VECTOR alone never enables buffer-pointer",
        "@g%u",
    ):
        if tok not in dec_c + dec_h:
            fail(f"decoder missing Item 403 global-memory token: {tok!r}")
    for tok in (
        "#define NV_FUNC_CODE_INST_EXTRACTELT 6u",
        "#define NVMTL_AIR_SEM_INST_EXTRACTELT 9u",
        "static int nv_sem_extractelt_elem_type(",
        "static int nv_sem_extractelt_index(",
        "static int nv_sem_inst_extractelt(",
        "case NV_FUNC_CODE_INST_EXTRACTELT:",
        "inst.kind = NVMTL_AIR_SEM_INST_EXTRACTELT;",
        "inst.operands[0] = agg;",
        "inst.operands[1] = idx;",
        "extractelement ",
    ):
        if tok not in dec_c + dec_h:
            fail(f"decoder missing Item 403 EXTRACTELT token: {tok!r}")
    for tok in (
        "#define NV_BINOP_LSHR                8u",
        "#define NV_BINOP_AND                 10u",
        "#define NVMTL_AIR_SEM_CAST_TRUNC 0u",
        "#define NVMTL_AIR_SEM_INST_LSHR 10u",
        "#define NVMTL_AIR_SEM_INST_AND  11u",
        "static int nv_sem_type_int_bits(",
        "static int nv_sem_operand_defined(",
        "static int nv_sem_lshr_shift(",
        "inst.kind = opcode == NV_BINOP_LSHR ? NVMTL_AIR_SEM_INST_LSHR",
        "case NVMTL_AIR_SEM_INST_LSHR:",
        "trunc ",
        '"lshr "',
        '"and "',
        "rec->ops[2] == NV_BINOP_LSHR || rec->ops[2] == NV_BINOP_AND",
        "rec->ops[2] == NVMTL_AIR_SEM_CAST_TRUNC",
    ):
        if tok not in dec_c + dec_h:
            fail(f"decoder missing Item 403 CAST/BINOP token: {tok!r}")
    for tok in ("#define NVMTL_AIR_SEM_INST_BR      6u",
                "#define NVMTL_AIR_SEM_INST_CBR     7u",
                "#define NVMTL_AIR_SEM_INST_INSERTVALUE 8u",
                "#define NVMTL_AIR_SEM_INST_EXTRACTELT 9u",
                "#define NVMTL_AIR_SEM_INST_LSHR 10u",
                "#define NVMTL_AIR_SEM_INST_AND  11u"):
        if tok not in dec_c + dec_h:
            fail(f"decoder missing merged BR/CBR/INSERTVALUE/EXTRACTELT/LSHR/AND numbering token: {tok!r}")
    for bad_tok in ("#define NVMTL_AIR_SEM_INST_EXTRACTELT 8u",
                    "#define NVMTL_AIR_SEM_INST_INSERTVALUE 9u",
                    "#define NVMTL_AIR_SEM_INST_INSERTVALUE 10u",
                    "#define NVMTL_AIR_SEM_INST_INSERTVALUE 11u",
                    "#define NVMTL_AIR_SEM_INST_LSHR 8u",
                    "#define NVMTL_AIR_SEM_INST_LSHR 9u",
                    "#define NVMTL_AIR_SEM_INST_AND  8u",
                    "#define NVMTL_AIR_SEM_INST_AND  9u"):
        if bad_tok in dec_c + dec_h:
            fail(f"decoder uses conflicting Item 392/398/403 internal numbering: {bad_tok!r}")
    if "is_store && g->is_constant" in dec_c:
        fail("decoder retained Item 389 is_constant-only store acceptance")
    if "rec->code == NV_FUNC_CODE_INST_LOAD &&" not in dec_c or \
            "rec->code == NV_FUNC_CODE_INST_STORE &&" not in dec_c:
        fail("decoder missing FLOAT_VECTOR load/store gate")
    for tok in (
        "Item 403",
        "nv_sem_global_alias_ok",
        "nv_sem_global_initializer_ok",
        "memcmp(sem->strtab + g->name_offset",
        "Item 387",
        "Item 382",
    ):
        if tok not in dec_c + dec_h:
            fail(f"decoder missing Item 403/387/382 contract token: {tok!r}")
    for tok in (
        "idxconst_is_zero",
        "NVMTL_AIR_SEM_CONST_NULL",
        "Item 380/383",
    ):
        if tok not in dec_c + dec_h:
            fail(f"decoder missing Item 380/383 named-metadata zero token: {tok!r}")
    for tok in (
        "uint32_t func_const_count;",
        "sem->func_const_count = 0u;",
        "sem->func_const_count >= NVMTL_AIR_SEM_MAX_FUNC_CONSTANTS ||",
        "if (sem->in_function) sem->func_const_count++;",
        "if (sem->mod.const_count >= NVMTL_AIR_SEM_MAX_CONSTANTS ||",
        "!nv_sem_value_room(sem, 1u))",
        "nv_sem_add_const_full",
    ):
        if tok not in dec_c + dec_h:
            fail(f"decoder missing Item 381 local-budget token: {tok!r}")
    if "sem->mod.const_count >= NVMTL_AIR_SEM_MAX_FUNC_CONSTANTS" in dec_c:
        fail("decoder retained legacy shared-16 predicate instead of per-function count")
    for tok in (
        "#define NV_CST_CODE_UNDEF            3u",
        "#define NV_CST_CODE_POISON           26u",
        "nv_sem_add_const_full",
        "NVMTL_AIR_SEM_CONST_UNDEF",
        "NVMTL_AIR_SEM_CONST_POISON",
        "lane_non_exec",
        "out->executable = 0u",
        "c->record_code = record_code;",
        "#define NV_MD_CODE_DISTINCT_NODE     5u",
        "md_record5_entry",
        "#define NVMTL_AIR_SEM_MAX_MD_NODE_OPERANDS 68u",
        "#define NVMTL_AIR_SEM_MAX_MD_NODE_OPERANDS_LARGE 255u",
        "#define NVMTL_AIR_SEM_MAX_MD_NODE_POOL 1024u",
        "#define NVMTL_AIR_SEM_MAX_MD_OPERANDS    16u",
        "#define NVMTL_AIR_SEM_MAX_MD_NAME        32u",
        "#define NVMTL_AIR_SEM_MAX_OB_TAGS        8u",
        "#define NVMTL_AIR_DECODE_MAX_RECORD_OPERANDS    64u",
        "#define NVMTL_AIR_SEM_MAX_GLOBALS        192u",
        "#define NVMTL_AIR_SEM_MAX_FUNCTION_DEFS  80u",
        "#define NVMTL_AIR_SEM_MAX_FUNCTION_DECLS 96u",
        "#define NVMTL_AIR_SEM_MAX_CONSTANTS      256u",
        "#define NVMTL_AIR_SEM_MAX_VALUES         (",
        "#define NVMTL_AIR_SEM_MAX_FUNC_CONSTANTS 16u",
        "#define NVMTL_AIR_SEM_MAX_MODULE_BYTES   (1280u * 1024u)",
        "#define NVMTL_AIR_SEM_MAX_METADATA       1024u",
        "#define NVMTL_AIR_SEM_MAX_INSTRS         16u",
    ):
        if tok not in dec_c + dec_h:
            fail(f"decoder missing preserved boundary token: {tok!r}")
    if dec_c.count("if (sem->mod.const_count >= NVMTL_AIR_SEM_MAX_CONSTANTS ||") < 1 or \
            dec_c.count("sem->func_const_count >= NVMTL_AIR_SEM_MAX_FUNC_CONSTANTS ||") < 1 or \
            dec_c.count("!nv_sem_value_room(sem, 1u))") < 1:
        fail("decoder dropped module 256 / per-function 16 / value-room budget")
    if dec_c.count("static int nv_sem_finalize(nv_state_t *s)") != 1:
        fail("decoder must retain the single unchanged finalize entry point")
    for needle in ("cece5565", "87136", "52552", "RenderBox", "block=15:record=5",
                   "NV_MD_CODE_DISTINCT_NODE == 5u", "block=12:record=1",
                   "ba3aeebf074a2cd2", "323640d96cc64fe1"):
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
    src = "tests/test_item403_air_cast_binop_subset.c"
    name = "test_item403_air_cast_binop_subset"
    asan = ["-O0", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-fno-omit-frame-pointer"]
    asan_env = {"ASAN_OPTIONS": "detect_leaks=0",
                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}

    for extra, defs, outname, label, env in (
        ([], [], name, "normal", None),
        (asan, ["-DITEM403_SANITIZER=1"], name + "_asan", "sanitizer", asan_env),
    ):
        binp = OUT / outname
        proc = run([cc] + common + extra + defs + [
            src, "src/nmplugin/nvmtl_air_decode.c",
            "src/nmplugin/nvmtl_air_constants.c", "-o", str(binp)])
        if proc.returncode != 0:
            fail(f"{label} compile failed: {proc.stderr.strip()[:800]}")
            continue
        proc = run([str(binp)], timeout=240, env=env)
        if proc.returncode != 0 or "test_item403_air_cast_binop_subset: OK" not in proc.stdout:
            fail(f"{label} run failed rc={proc.returncode}: "
                 f"{proc.stdout.strip()[-500:]} {proc.stderr.strip()[-800:]}")
        else:
            m = re.search(r"\((\d+) checks", proc.stdout)
            if m and label == "normal":
                checks = int(m.group(1))
            print(f"{label}: {proc.stdout.strip()}")

    for extra, defs, outname, label, env in (
        ([], [], name + "_alloc", "alloc-hook", None),
        (asan, ["-DITEM403_SANITIZER=1"], name + "_alloc_asan",
         "alloc-hook-sanitizer", asan_env),
    ):
        decobj = OUT / (outname + "_dec.o")
        cstobj = OUT / (outname + "_consts.o")
        tobj = OUT / (outname + "_test.o")
        binp = OUT / outname
        proc = run([cc] + common + extra +
                   ["-Dcalloc=item403_test_calloc", "-Dfree=item403_test_free",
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
                   ["-DITEM403_ALLOC_HOOK=1", "-c", src, "-o", str(tobj)])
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
             "tests/test_item403_air_cast_binop_subset.c",
             "tests/test_item403_air_cast_binop_subset.py"]
    proc = run(["python3", "-B", ".github/scripts/privacy_audit.py",
                "--repo-root", str(ROOT), "--files", *files])
    if proc.returncode != 0:
        fail(f"privacy_audit failed: "
             f"{(proc.stdout.strip() or proc.stderr.strip())[:400]}")

    if failures:
        for msg in failures:
            print(f"FAIL: {msg}", file=sys.stderr)
        print(f"test_item403_air_cast_binop_subset.py: "
              f"{len(failures)} violation(s)", file=sys.stderr)
        return 1
    print(f"test_item403_air_cast_binop_subset.py: OK ({checks} checks normal + "
          f"{alloc_checks} alloc-hook; AddressSanitizer/UBSan + leaks; "
          "Item 403 bounded FLOAT_VECTOR TRUNC/LSHR/AND CAST+BINOP subset ported "
          "onto merged Item 402/409 base (BR=6/CBR=7/INSERTVALUE=8/EXTRACTELT=9/"
          "LSHR=10/AND=11) with exact widths, constant in-range LSHR shift, "
          "operand order, preserved global/alias STORE refusal, unchanged "
          "budgets/finalize/gateway/backend + 8-block/624/256 boundaries, BR/CBR, "
          "dominance, cross-branch constant visibility, cross-function "
          "numbering reuse, illegal refs, truncation, terminator errors, "
          "loop/PHI/SWITCH/downstream-unsupported strict rejection with no "
          "fallback, failure no partial publish, 512 KiB thread stack; "
          "CPU-only offline)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
