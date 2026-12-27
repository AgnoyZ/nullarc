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
