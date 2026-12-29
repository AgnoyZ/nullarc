#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 399 port verification test runner.

Compiles/runs tests/test_item399_air_global_load_port.c in normal and
AddressSanitizer/UBSan modes with leak checking, and audits the merged decoder
boundary: Item 395 restricted addrspace(2) global-LOAD increment preserved on
the Item 396 baseline, Item 392 single-block interpolation and BR/CBR/
INSERTVALUE numbering (6/7/8), Item 390 read-only descriptor API, Item 393
validator secondary-index refusal, unchanged gateway/constants hashes and
budgets, single finalize entry, and privacy. CPU-only offline, nice 15.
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
OUT = ROOT / "build" / "item399" / "audit"
CC = os.environ.get("CC", "cc")


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def sha(rel: str) -> str:
    return hashlib.sha256((ROOT / rel).read_bytes()).hexdigest()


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

    dec_c = read("src/nmplugin/nvmtl_air_decode.c")
    dec_h = read("src/nmplugin/nvmtl_air_decode.h")
    val_c = read("evidence/probe/item393_validator.c")
    test_c = read("tests/test_item399_air_global_load_port.c")

    for tok in (
        "NV_SEM_GLOBAL_MEM_ADDRSPACE 2u",
        "nv_sem_mod_find_pointer_type",
        "nv_sem_global_mem_type_ok",
        "nv_sem_global_alias_ok",
        "nv_sem_global_initializer_ok",
        "nv_sem_global_mem_ref_ok",
        "nv_sem_resolve_mem_operand",
        "if (is_store) return 0;",
        "nv_sem_check_global_aliases",
        "if (rc == NVMTL_AIR_DECODE_OK) rc = nv_sem_finalize(s);",
        "if (rc == NVMTL_AIR_DECODE_OK) rc = nv_sem_check_global_aliases(s);",
        "@g%u",
        "mod->globals[v->index].value_id",
        "rec->code == NV_FUNC_CODE_INST_STORE &&",
        "rec->code == NV_FUNC_CODE_INST_LOAD &&",
        "nvmtl_air_decode_descriptor_parse",
        "static int nv_sem_finalize(nv_state_t *s)",
    ):
        if tok not in dec_c + dec_h:
            failures.append(f"decoder missing Item 399 token: {tok!r}")
    for tok in (
        "#define NVMTL_AIR_SEM_INST_BR      6u",
        "#define NVMTL_AIR_SEM_INST_CBR     7u",
        "#define NVMTL_AIR_SEM_INST_INSERTVALUE 8u",
        "#define NVMTL_AIR_SEM_STRUCT_INTERP_FIELDS 2u",
        "#define NVMTL_AIR_SEM_MAX_BLOCKS         8u",
        "#define NVMTL_AIR_SEM_MAX_FUNC_CONSTANTS 16u",
        "#define NVMTL_AIR_SEM_MAX_CONSTANTS      256u",
        "#define NVMTL_AIR_SEM_MAX_MODULE_BYTES   (1280u * 1024u)",
        "#define NVMTL_AIR_SEM_MAX_METADATA       1024u",
    ):
        if tok not in dec_h:
            failures.append(f"header missing preserved contract token: {tok!r}")
    if dec_c.count("static int nv_sem_finalize(nv_state_t *s)") != 1:
        failures.append("decoder must retain exactly one finalize entry")
    if dec_c.count("block_count != 1u") < 3:
        failures.append("single-block interpolation guards reduced")
    if "secondary_operand_proven" not in val_c or \
            "secondary_i32_unproven" not in val_c or \
            "execution_permitted" not in val_c:
        failures.append("validator lost unknown secondary-index refusal")
    pinned = {
        "src/nmplugin/nvmtl_air_gateway.c":
            "7d1ee4a9d28d38e72aceb1a0f969d021904689a9da1aec58ce73a050e79e1ab6",
        "src/nmplugin/nvmtl_air_gateway.h":
            "e0df5befebf3b48c7cdb19daba7751b61930893e62d6f30571f7d925c551f0dc",
        "src/nmplugin/nvmtl_air_constants.c":
            "f3832a6d4af2829a9abf005e0bbb58b1ceee0ed5f2c52a96b383f5bd5f8f246c",
        "src/nmplugin/nvmtl_air_constants.h":
            "b3fbbe51338238385b95620511e8e7f7fe759bcfc90124d4c8522e3c9f13daf8",
    }
    for rel, want in pinned.items():
        got = sha(rel)
        if got != want:
            failures.append(f"{rel} changed: {got} != {want}")

    for needle in ("3931db71", "SkyLight", "SimpleColorFragment", "RenderBox"):
        if needle in test_c:
            failures.append(f"test C special-cases sample literal {needle!r}")
    for bad, pat in (
        ("dlopen", r"\bdlopen\s*\("), ("dlsym", r"\bdlsym\s*\("),
        ("posix_spawn", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
        ("popen/system", r"\b(?:popen|system)\s*\("),
        ("getenv", r"\b(?:getenv|setenv|unsetenv)\s*\("),
        ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
        ("Vulkan call", r"\b(?:vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*)\s*\("),
    ):
        if re.search(pat, test_c):
            failures.append(f"test C must not contain {bad}")

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1

    OUT.mkdir(parents=True, exist_ok=True)
    cc = shutil.which(CC) or CC
    common = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
              "-Isrc/nmplugin", "-Itests", "-Ievidence/probe"]
    sources = [
        "tests/test_item399_air_global_load_port.c",
        "src/nmplugin/nvmtl_air_decode.c",
        "src/nmplugin/nvmtl_air_constants.c",
        "evidence/probe/item393_validator.c",
    ]
    name = "test_item399_air_global_load_port"
    marker = "test_item399_air_global_load_port: OK"
    asan = ["-O0", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-fno-omit-frame-pointer"]
    asan_env = {"ASAN_OPTIONS": "detect_leaks=0",
                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}
    for extra, defs, outname, label, env in (
        ([], [], name, "normal", None),
        (asan, ["-DITEM399_SANITIZER=1"], name + "_asan", "sanitizer", asan_env),
    ):
        binp = OUT / outname
        proc = run([cc] + common + extra + defs + sources + ["-o", str(binp)])
        if proc.returncode != 0:
            failures.append(f"{label} compile failed: {proc.stderr.strip()[:1000]}")
            continue
        proc = run([str(binp)], timeout=240, env=env)
        if proc.returncode != 0 or marker not in proc.stdout:
            failures.append(f"{label} run failed rc={proc.returncode}: "
                            f"{proc.stdout.strip()[-500:]} {proc.stderr.strip()[-1000:]}")
        else:
            m = re.search(r"\((\d+) checks", proc.stdout)
            if m and label == "normal":
                checks = int(m.group(1))
            print(f"{label}: {proc.stdout.strip()}")
    leaks = shutil.which("leaks")
    if leaks and (OUT / name).is_file():
        proc = run([leaks, "--atExit", "--", str(OUT / name)], timeout=240)
        if proc.returncode != 0 or "0 leaks for 0 total leaked bytes" not in proc.stdout:
            failures.append(f"leaks check failed/reported leak: "
                            f"rc={proc.returncode} {proc.stdout[-400:]}")
        else:
            print("leaks: 0 leaks for 0 total leaked bytes")
    elif not leaks:
        failures.append("leaks tool unavailable")

    files = [
        "src/nmplugin/nvmtl_air_decode.c",
        "src/nmplugin/nvmtl_air_decode.h",
        "tests/test_item399_air_global_load_port.c",
        "tests/test_item399_air_global_load_port.py",
        "tests/test_item395_air_global_mem.c",
        "tests/test_item395_air_global_mem.py",
    ]
    proc = run(["python3", "-B", ".github/scripts/privacy_audit.py",
                "--repo-root", str(ROOT), "--files", *files])
    if proc.returncode != 0:
        failures.append(f"privacy_audit failed: "
                        f"{(proc.stdout.strip() or proc.stderr.strip())[:400]}")

    if failures:
        for msg in failures:
            print(f"FAIL: {msg}", file=sys.stderr)
        print(f"test_item399_air_global_load_port.py: "
              f"{len(failures)} violation(s)", file=sys.stderr)
        return 1
    print(f"test_item399_air_global_load_port.py: OK ({checks} checks normal + "
          "AddressSanitizer/UBSan + leaks; 399 global-LOAD port on 396 baseline, "
          "BR/CBR/INSERTVALUE 6/7/8, single-block interpolation, descriptor "
          "before/after state consistency, unknown secondary refusal, tamper "
          "negative, 512 KiB stack; CPU-only offline)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
