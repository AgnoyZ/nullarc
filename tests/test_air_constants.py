#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Independent AIR CONSTANTS_BLOCK (block 11) decoder audit and regressions.

CPU-only, offline, single-threaded, nice 15. Verifies fixed SHA-256 hashes of
the merged prerequisite sources on integrated main (PR #290 tool, PR #293
block 13 / container decode, PR #295 type table, plus later main changes) and
stops on any drift; old prerequisite combinations are never overlaid onto
production source, then:

  * builds/runs tests/test_air_constants.c (normal, sanitizer, leaks);
  * runs existing type-table, block-13, bitstream and semantic regressions;
  * extracts the fixed PR #290 manifest sample (19 files, 3,523 entries, same
    187 raw-AIR SHA-256 digest) and replays every real block-11 record through
    the independent module via tests/test_air_constants_replay.c (which uses
    the existing Item 303 bounded bitstream reader read-only);
  * checks truncation/out-of-bounds extraction rejection;
  * audits module source, symbols, direct dependencies and dynamic-loading /
    fallback tokens, and runs the repository privacy and dependency scripts.

Block-level success is reported separately and is never treated as full-chain
AIR decode success: on integrated main after PR #301 the full chain still
fails closed at the deferred TYPE_BLOCK semantic consumer (block 17 records
6/10/16 distribution 81/72/34), not block 10. Nothing is committed, deployed,
installed, rebooted or dispatched to a GPU.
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
BUILD = ROOT / "build" / "air_constants"
COMBINED = BUILD / "combined"
AUDIT = BUILD / "audit"
CC = os.environ.get("CC", "cc")

BASELINE = {
    "origin_main": "9e756b043781db7468b5de41de48da58b41ca3a8",
    "integration_main": "6fcd4a1f9fbd97eda103b7a6fc93e266debde34b",
    "item336_pr": 293,
    "item336_commit": "576a72e48f2e2d2487ac34d4eb9f83ec3c1013a1",
    "item339_pr": 295,
    "item339_commit": "07b204107398ed1611794a928f5798a8b1826fc4",
    "item330_pr": 290,
    "item330_commit": "97ffc64f3c03ccdbbf5fc467625961ade77c1284",
}

# Fixed expected dependency hashes (never computed from the files under test).
# Old prerequisite composition (PR #293 + PR #295 overlay) produced decoder C
# 77bb11fc... and header af094edf.... Real integrated main
# (6fcd4a1f, after PR #293/#295/#301/#296/#327 and other merges) has decoder C
# ee55e7c0... and header bf5102a8...; the semantic test and all four PR #290
# tool files below are unchanged from the old composition.
EXPECTED_DEP_SHA256 = {
    "src/nmplugin/nvmtl_air_decode.c":
        "10ba2f354f7503137af71b7cb9043a2e04a0fbab7679b6a12eb9110098025046",
    "src/nmplugin/nvmtl_air_decode.h":
        "34ee97148227845e7dafe4d98418cd3f2eec50e2363d5ecd3c7c47531e45cb20",
    "tests/test_air_decode_semantic.c":
        "67a36deef42f03959ebf2097ea1bc6e979e91d194a3571380a85072b4ef2239c",
    "tools/item330_air_corpus/air_corpus.py":
        "c5d1a7a5320a9789d53caf8822a760aa807cd8c03aa6404cb5d4cea23d2b2782",
    "tools/item330_air_corpus/air_corpus_probe.c":
        "8faebbc27c5e9eb3411957e1d8cc26439e6540843e6b741cf0329b92c9590caf",
    "tools/item330_air_corpus/build_probe.sh":
        "9d01110626e66605ac8bf2d301af08167f8dcb4a4686dc0c32dea5efbf9f1beb",
    "tools/item330_air_corpus/manifest.json":
        "385076643971ebafdece76b7f41d8dcc2c2403e8466086899b90e4ee399ba64d",
}

EXPECTED_SAMPLE_DIGEST = \
    "323640d96cc64fe1b2d9dc8239e3217ce1bbe91b1fc330066354112ac4f21c5b"
EXPECTED_SAMPLE = {
    "files": 19,
    "entries": 3523,
    "modules": 2458,
    "sampled": 187,
    "per_framework": {
        "QuartzCore": 48, "CoreImage": 48, "SkyLight": 31,
        "RenderBox": 48, "MediaCoreUI": 12,
    },
}

NEW_FILES = [
    "src/nmplugin/nvmtl_air_constants.c",
    "src/nmplugin/nvmtl_air_constants.h",
    "tests/test_air_constants.c",
    "tests/test_air_constants_replay.c",
    "tests/test_air_constants.py",
]

# Necessary PR test adaptations: existing unwired-production audits must
# recognize the new independent nvmtl_air_constants module as a read-only
# type-table/status consumer; these test files are otherwise untouched.
NECESSARY_TEST_ADAPTATIONS = [
    "tests/test_item303_air_decode_boundary.py",
    "tests/test_item316_air_real_decode.py",
    "tests/test_item318_air_strict_loader.py",
    "tests/test_item319_air_buffer_ops.py",
]
PR_FILES = NEW_FILES + NECESSARY_TEST_ADAPTATIONS


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd, cwd=ROOT, timeout=600, env=None):
    e = os.environ.copy()
    if env:
        e.update(env)
    return subprocess.run([str(c) for c in cmd], cwd=str(cwd), text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          timeout=timeout, env=e, errors="replace")


def git(*args, cwd=ROOT, binary=False):
    return subprocess.run(["git", *args], cwd=str(cwd),
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=(not binary), check=False)


def resolve_source_tree() -> pathlib.Path:
    """Use the real merged source tree and never overlay old prerequisites.

    The original PR head was based on pre-merge main; this branch integrates
    real main (6fcd4a1f) which already contains PR #290/#293/#295 plus later
    changes. All verification uses the source tree itself after the fixed
    dependency hashes below are checked; any missing merged prerequisite marker
    fails closed instead of patching old prerequisite commits over production
    source.
    """
    header = ROOT / "src" / "nmplugin" / "nvmtl_air_decode.h"
    tool = ROOT / "tools" / "item330_air_corpus" / "air_corpus.py"
    if not header.is_file() or not tool.is_file():
        raise SystemExit(
            "DRIFT: merged prerequisite sources missing; refusing old overlay")
    text = header.read_text(encoding="utf-8")
    for tok in ("NVMTL_AIR_SEM_TYPE_STRUCT",
                "NVMTL_AIR_SEM_MAX_STRUCT_FIELDS",
                "NVMTL_AIR_SEM_MAX_ATTR_GROUPS"):
        if tok not in text:
            raise SystemExit(
                f"DRIFT: merged main header missing prerequisite marker {tok!r}; "
                "refusing old overlay")
    return ROOT


def build_and_run_c(bin_root: pathlib.Path, combined: pathlib.Path,
                    summary: dict) -> list[str]:
    failures: list[str] = []
    cc = shutil.which(CC) or CC
    cflags = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
              "-Isrc/nmplugin"]
    AUDIT.mkdir(parents=True, exist_ok=True)

    def compile_run(src: str, name: str, marker: str, extra=None,
                    timeout=240, env=None):
        binp = bin_root / name
        cmd = [cc] + cflags + (extra or []) + [
            src, "src/nmplugin/nvmtl_air_constants.c", "-o", str(binp)]
        p = run(cmd, cwd=combined)
        if p.returncode != 0:
            failures.append(f"compile {name}: {p.stderr.strip()[:400]}")
            return None
        p = run([str(binp)], cwd=combined, timeout=timeout, env=env)
        if p.returncode != 0 or marker not in p.stdout:
            failures.append(f"run {name} rc={p.returncode}: "
                            f"{p.stdout[-300:]} {p.stderr[-300:]}")
            return None
        m = re.search(r"\((\d+) checks", p.stdout)
        summary.setdefault("c_tests", {})[name] = {
            "ok": True, "checks": int(m.group(1)) if m else None,
        }
        return p.stdout.strip()

    out = compile_run("tests/test_air_constants.c", "test_air_constants",
                      "test_air_constants: OK")
    if out:
        print("unit:", out)
    # Sanitizers and platform leak check.
    asan_bin = bin_root / "test_air_constants_asan"
    p = run([cc] + cflags + [
        "-O0", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-fno-omit-frame-pointer", "tests/test_air_constants.c",
        "src/nmplugin/nvmtl_air_constants.c", "-o", str(asan_bin)], cwd=combined)
    if p.returncode != 0:
        failures.append(f"asan compile: {p.stderr.strip()[:400]}")
    else:
        p = run([str(asan_bin)], cwd=combined, timeout=300,
                env={"ASAN_OPTIONS": "detect_leaks=0",
                     "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})
        if p.returncode != 0 or "test_air_constants: OK" not in p.stdout:
            failures.append(f"asan run rc={p.returncode}: {p.stdout[-300:]} {p.stderr[-300:]}")
        else:
            summary.setdefault("c_tests", {})["test_air_constants_asan"] = {"ok": True}
    leaks = shutil.which("leaks")
    if leaks and (bin_root / "test_air_constants").is_file():
        p = run([leaks, "--atExit", "--", str(bin_root / "test_air_constants")],
                cwd=combined, timeout=300)
        if p.returncode != 0 or "0 leaks for 0 total leaked bytes" not in p.stdout:
            failures.append(f"leaks check failed: {p.stdout[-300:]} {p.stderr[-200:]}")
        else:
            summary.setdefault("c_tests", {})["leaks"] = {"ok": True}
    # Replay harness build/run (normal + ASAN).
    replay_bin = bin_root / "test_air_constants_replay"
    p = run([cc] + cflags + [
        "tests/test_air_constants_replay.c",
        "src/nmplugin/nvmtl_air_constants.c", "-o", str(replay_bin)],
        cwd=combined)
    if p.returncode != 0:
        failures.append(f"replay compile: {p.stderr.strip()[:500]}")
    replay_asan = bin_root / "test_air_constants_replay_asan"
    p = run([cc] + cflags + [
        "-O0", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-fno-omit-frame-pointer", "tests/test_air_constants_replay.c",
        "src/nmplugin/nvmtl_air_constants.c", "-o", str(replay_asan)],
        cwd=combined)
    if p.returncode != 0:
        failures.append(f"replay asan compile: {p.stderr.strip()[:500]}")
    return failures


def run_existing_regressions(combined: pathlib.Path, summary: dict) -> list[str]:
    failures: list[str] = []
    cc = shutil.which(CC) or CC
    audit = combined / "build" / "air_constants_audit"
    audit.mkdir(parents=True, exist_ok=True)
    cflags = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
              "-Isrc/nmplugin"]
    for src, name, marker in (
        ("tests/test_air_decode_bitstream.c", "bitstream",
         "test_air_decode_bitstream: OK"),
        ("tests/test_air_decode_semantic.c", "semantic",
         "test_air_decode_semantic: OK"),
        ("tests/test_item336_air_block13.c", "item336",
         "test_item336_air_block13: OK"),
    ):
        binp = audit / f"reg_{name}"
        p = run([cc] + cflags + [src, "src/nmplugin/nvmtl_air_decode.c",
                                 "-o", str(binp)], cwd=combined)
        if p.returncode != 0:
            failures.append(f"regression compile {src}: {p.stderr.strip()[:300]}")
            continue
        p = run([str(binp)], cwd=combined, timeout=180)
        if p.returncode != 0 or marker not in p.stdout:
            failures.append(f"regression run {name} rc={p.returncode}: "
                            f"{p.stdout[-200:]} {p.stderr[-200:]}")
        else:
            m = re.search(r"\((\d+) checks", p.stdout)
            summary.setdefault("regressions", {})[name] = {
                "ok": True, "checks": int(m.group(1)) if m else None,
            }
            print(f"regression {name}: {p.stdout.strip()}")
    for script in ("tests/test_item339_air_type_table.py",
                   "tests/test_item336_air_block13.py"):
        p = run(["python3", "-B", script], cwd=combined, timeout=600)
        if p.returncode != 0 or "OK" not in p.stdout:
            failures.append(f"{script} failed rc={p.returncode}: "
                            f"{p.stdout[-300:]} {p.stderr[-300:]}")
        else:
            summary.setdefault("regressions", {})[pathlib.Path(script).name] = {
                "ok": True,
            }
            print(f"regression {pathlib.Path(script).name}: {p.stdout.strip()}")
    return failures


def load_air_corpus(combined: pathlib.Path):
    tool = combined / "tools" / "item330_air_corpus" / "air_corpus.py"
    spec = importlib.util.spec_from_file_location("item330_air_corpus", tool)
    if spec is None or spec.loader is None:
        raise RuntimeError("cannot load item330 corpus tool")
    mod = importlib.util.module_from_spec(spec)
    sys.modules["item330_air_corpus"] = mod
    spec.loader.exec_module(mod)
    return mod


def prepare_samples(combined: pathlib.Path, audit: pathlib.Path):
    ac = load_air_corpus(combined)
    manifest_path = combined / "tools" / "item330_air_corpus" / "manifest.json"
    manifest = ac.load_manifest(str(manifest_path))
    limits = manifest["limits"]
    budget = ac.Budget(limits["max_read_bytes_total"])
    containers, fw_info = ac.resolve_inputs(manifest, budget=budget, limits=limits)
    present = sum(1 for fw in ac.SYSTEM_FRAMEWORK_ROOTS
                  if fw_info[fw]["status"] == "ok" and
                  fw_info[fw]["inputs_present"] == fw_info[fw]["inputs_listed"])
    if len(containers) != EXPECTED_SAMPLE["files"] or present != len(fw_info):
        return None, {
            "status": "unavailable",
            "reason": "manifest inputs unavailable",
            "containers_present": len(containers),
        }
    inv = ac.Inventory(manifest, limits, budget)
    for c in containers:
        ac.inventory_container(inv, c)
    selected = ac.select_samples(inv, limits)
    per_fw = {fw: len(selected[fw]) for fw in ac.SYSTEM_FRAMEWORK_ROOTS}
    entries = [inv.entries[i] for fw in ac.SYSTEM_FRAMEWORK_ROOTS
               for i in selected[fw]]
    entries_unique = inv.global_counts["entries_unique"]
    modules_unique = inv.global_counts["modules_unique"]
    shas = []
    blobs = []
    rb = ac.Budget(limits["max_read_bytes_total"])
    for e in entries:
        with open(e["container_path"], "rb") as f:
            w = ac.pread_exact(f.fileno(), e["abs_offset"], e["wrapper_bytes"], rb)
        magic, ver, woff, wsize, _cpu = __import__("struct").unpack_from(
            "<IIIII", w, 0)
        if magic != 0x0B17C0DE or ver != 0 or woff < 20 or woff + wsize > len(w):
            raise RuntimeError("sample wrapper invalid")
        raw = w[woff:woff + wsize]
        if raw[:4] != b"BC\xc0\xde":
            raise RuntimeError("sample raw AIR magic invalid")
        shas.append(hashlib.sha256(raw).hexdigest())
        blobs.append(raw)
    digest = hashlib.sha256("".join(sorted(shas)).encode()).hexdigest()
    sample = {
        "files": len(containers),
        "entries": entries_unique,
        "modules": modules_unique,
        "sampled": len(entries),
        "unique_raw_air_sha256": len(set(shas)),
        "raw_air_sha256_digest": digest,
        "per_framework": per_fw,
    }
    ok = (sample["files"] == EXPECTED_SAMPLE["files"] and
          sample["entries"] == EXPECTED_SAMPLE["entries"] and
          sample["modules"] == EXPECTED_SAMPLE["modules"] and
          sample["sampled"] == EXPECTED_SAMPLE["sampled"] and
          sample["unique_raw_air_sha256"] == EXPECTED_SAMPLE["sampled"] and
          per_fw == EXPECTED_SAMPLE["per_framework"] and
          digest == EXPECTED_SAMPLE_DIGEST)
    if not ok:
        raise RuntimeError(f"sample baseline mismatch: {sample}")
    samples_path = audit / "samples.bin"
    import struct
    with samples_path.open("wb") as f:
        f.write(b"NACONST1")
        f.write(struct.pack("<I", len(blobs)))
        for blob in blobs:
            f.write(struct.pack("<I", len(blob)))
            f.write(blob)
    return samples_path, {"status": "measured", **sample}


def run_replay(combined: pathlib.Path, audit: pathlib.Path, summary: dict) -> list[str]:
    failures: list[str] = []
    samples_path, sample = prepare_samples(combined, audit)
    summary["sample"] = sample
    if samples_path is None:
        failures.append(f"sample unavailable: {sample}")
        return failures
    print("sample:", json.dumps(sample, sort_keys=True))
    replay_bin = audit / "test_air_constants_replay"
    replay_json = audit / "replay.json"
    if not replay_bin.is_file():
        failures.append("replay binary missing")
        return failures
    p = run([str(replay_bin), str(samples_path), "--json-out",
             str(replay_json)], cwd=combined, timeout=300)
    if p.returncode != 0 or not replay_json.is_file():
        failures.append(f"replay run rc={p.returncode}: {p.stderr[-300:]}")
        return failures
    rp = json.loads(replay_json.read_text(encoding="utf-8"))
    summary["replay"] = rp
    expected = {
        "samples": {"total": 187, "parsed": 187, "failed": 0},
        "module_blocks": 187, "module_ok": 133,
        "function_blocks": 536, "function_ok": 73,
    }
    if rp["samples"]["total"] != 187 or rp["samples"]["parsed"] != 187 or \
            rp["samples"]["failed"] != 0:
        failures.append(f"replay sample outcome mismatch: {rp['samples']}")
    b = rp["blocks"]
    if (b["module_total"], b["module_ok"], b["function_total"],
            b["function_ok"]) != (187, 133, 536, 73):
        failures.append("replay block totals mismatch")
    if b["module_first_errors"] != {"unsupported_semantic:code=3": 54}:
        failures.append(f"module first errors mismatch: {b['module_first_errors']}")
    if b["function_first_errors"] != {
            "unsupported_semantic:code=3": 293,
            "unsupported_semantic:code=11": 47,
            "unsupported_semantic:code=20": 1,
            "unsupported_semantic:code=26": 122}:
        failures.append(f"function first errors mismatch: {b['function_first_errors']}")
    rec = rp["records"]
    if rec["module_by_code"] != {
            "1": 1019, "2": 531, "3": 57, "4": 5167, "7": 144,
            "11": 293, "22": 267}:
        failures.append("module record histogram mismatch")
    if rec["function_by_code"] != {
            "1": 3693, "2": 1417, "3": 754, "4": 3884, "6": 1973,
            "7": 434, "11": 144, "12": 4, "20": 43, "22": 3730,
            "26": 877}:
        failures.append("function record histogram mismatch")
    if rp["maxima"] != {
            "records_module": 217, "records_function": 381,
            "constants_module": 200, "constants_function": 374,
            "settypes_module": 17, "settypes_function": 28,
            "elements_module": 40, "elements_function": 4}:
        failures.append(f"maxima mismatch: {rp['maxima']}")
    if rec["module_accepted_by_kind"] != {
            "none": 0, "integer": 3781, "float": 0, "zero": 414,
            "aggregate": 0, "data": 169}:
        failures.append("module accepted kinds mismatch")
    if rec["function_accepted_by_kind"] != {
            "none": 0, "integer": 2700, "float": 1213, "zero": 564,
            "aggregate": 0, "data": 2013}:
        failures.append("function accepted kinds mismatch")
    # Selftest: truncation / block-length rejection.
    p = run([str(replay_bin), "--selftest", str(samples_path)],
            cwd=combined, timeout=300)
    try:
        selftest = json.loads(p.stdout.strip().splitlines()[-1])
    except Exception:
        selftest = {"ok": False, "raw": p.stdout[-300:]}
    summary["selftest"] = selftest
    if p.returncode != 0 or not selftest.get("ok") or \
            selftest.get("rejected", 0) == 0 or \
            selftest.get("rejected", 0) + selftest.get("accepted", 0) != \
            selftest.get("prefixes", -1):
        failures.append(f"selftest failed: {selftest}")
    # ASAN replay run (same statistics expected).
    replay_asan = audit / "test_air_constants_replay_asan"
    if replay_asan.is_file():
        asan_json = audit / "replay_asan.json"
        p = run([str(replay_asan), str(samples_path), "--json-out",
                 str(asan_json)], cwd=combined, timeout=600,
                env={"ASAN_OPTIONS": "detect_leaks=0",
                     "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})
        if p.returncode != 0 or not asan_json.is_file():
            failures.append(f"asan replay failed rc={p.returncode}: {p.stderr[-300:]}")
        else:
            if json.loads(asan_json.read_text(encoding="utf-8")) != rp:
                failures.append("asan replay statistics differ")
            else:
                summary["replay_asan"] = {"ok": True}
    if not failures:
        print("replay: OK (187 samples, 723 block-11 instances: 187 module + "
              "536 function; module ok 133/187, function ok 73/536; "
              "block-level only, full AIR decode remains rejected later: "
              "main block 17 deferred type records 6/10/16 = 81/72/34)")
        print("selftest:", json.dumps(selftest, sort_keys=True))
    return failures


def verify_dependency_tamper_rejection(audit: pathlib.Path,
                                       summary: dict) -> list[str]:
    """Negative check: a tampered pinned dependency must fail the hash gate (rc=2)."""
    failures: list[str] = []
    tamper = audit / "tamper_negative"
    if tamper.exists():
        shutil.rmtree(tamper)
    tamper.mkdir(parents=True)
    copy_files = ["tests/test_air_constants.py"] + list(EXPECTED_DEP_SHA256)
    for rel in copy_files:
        dst = tamper / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / rel, dst)
    dec = tamper / "src/nmplugin/nvmtl_air_decode.c"
    with dec.open("ab") as f:
        f.write(b"\n/* tampered dependency negative */\n")
    p = run([sys.executable, "-B", "tests/test_air_constants.py"],
            cwd=tamper, timeout=120)
    ok = (p.returncode == 2 and "DRIFT:" in p.stderr and
          "nvmtl_air_decode.c" in p.stderr)
    summary["tamper_negative"] = {
        "ok": ok, "rc": p.returncode,
        "stderr": p.stderr.strip()[:300],
    }
    if not ok:
        failures.append(
            f"tampered dependency negative was not rejected: rc={p.returncode} "
            f"{p.stderr.strip()[:200]}")
    shutil.rmtree(tamper, ignore_errors=True)
    return failures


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
CONSTANTS_FORBIDDEN_TOKENS = (
    "nvmtl_air_gateway", "nullarc_air_gateway", "NVMTL_AIR_GATEWAY",
    "nvmtl_air_loader_strict", "nvmtl_air_strict_",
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
    info = parse_public_decoder_header(dec_header_text)
    declared = (info["macros"] | info["enum_constants"] |
                info["typedefs"] | info["functions"])
    for name, text in (("nvmtl_air_constants.c", constants_c),
                       ("nvmtl_air_constants.h", constants_h)):
        code = strip_c_comments(text)
        scan = re.sub(r'#\s*include\s*[<"]nvmtl_air_decode\.h[>"]', " ", code)
        for token in sorted(set(DECODER_INTERFACE_RE.findall(scan))):
            if token not in CONSTANTS_READONLY_INTERFACES:
                if token in declared:
                    failures.append(f"constants module {name} must not reference {token}")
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
                failures.append(f"constants module {name} must not reference {bad}")
        for label, pat in CONSTANTS_FORBIDDEN_SOURCE_PATTERNS:
            if re.search(pat, code):
                failures.append(f"constants module {name} contains forbidden {label}")
    return failures


def scan_constants_production_wiring(root: pathlib.Path) -> list[str]:
    failures: list[str] = []
    plugin_dir = root / "src" / "nmplugin"
    if not plugin_dir.is_dir():
        return ["missing src/nmplugin directory"]
    for p in sorted(plugin_dir.iterdir()):
        if not p.is_file() or p.suffix not in (".c", ".h", ".m", ".mm"):
            continue
        if p.name in ("nvmtl_air_constants.c", "nvmtl_air_constants.h"):
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        if "nvmtl_air_constants" in text:
            failures.append(
                f"constants module must stay unwired; production file references it: {p.name}")
    return failures


def audit_constants_fixtures(summary: dict) -> list[str]:
    failures: list[str] = []
    checks = 0
    dec_h = (ROOT / "src/nmplugin/nvmtl_air_decode.h").read_text(encoding="utf-8")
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
    checks += 1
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
            failures.append(
                f"constants fixture {label!r} missing expected failure {needle!r}; got={got}")
        checks += 1
    with tempfile.TemporaryDirectory(prefix="item343-constants-wiring-") as td:
        root = pathlib.Path(td)
        plugin = root / "src" / "nmplugin"
        plugin.mkdir(parents=True)
        (plugin / "nvmtl_air_constants.c").write_text(fixture_c, encoding="utf-8")
        (plugin / "nvmtl_air_constants.h").write_text(fixture_h, encoding="utf-8")
        if scan_constants_production_wiring(root):
            failures.append("constants wiring positive fixture failed")
        checks += 1
        for name in ("NVMTLLibraryLoad.m", "nvmtl_air_gateway.c",
                     "nvmtl_air_loader_strict.c"):
            path = plugin / name
            path.write_text("/* negative fixture */ nvmtl_air_constants_init\n", encoding="utf-8")
            got = scan_constants_production_wiring(root)
            if not any(name in msg and "production file references it" in msg for msg in got):
                failures.append(f"wiring fixture {name} not rejected; got={got}")
            path.unlink()
            checks += 1
    summary["constants_audit_fixtures"] = {"ok": not failures, "checks": checks}
    return failures


def source_and_symbol_audit(combined: pathlib.Path, summary: dict) -> list[str]:
    failures: list[str] = []
    mod_c = (ROOT / "src/nmplugin/nvmtl_air_constants.c").read_text(encoding="utf-8")
    mod_h = (ROOT / "src/nmplugin/nvmtl_air_constants.h").read_text(encoding="utf-8")
    dec_h_text = (ROOT / "src/nmplugin/nvmtl_air_decode.h").read_text(encoding="utf-8")
    failures.extend(constants_module_source_failures(dec_h_text, mod_c, mod_h))
    failures.extend(scan_constants_production_wiring(ROOT))
    failures.extend(audit_constants_fixtures(summary))
    forbidden_patterns = [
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
    ]
    for name, text in (("nvmtl_air_constants.c", mod_c),
                       ("nvmtl_air_constants.h", mod_h)):
        for bad, pat in forbidden_patterns:
            if re.search(pat, text):
                failures.append(f"{name} contains {bad}")
        for needle in ("libLLVM", "air-opt", "libvulkan", "libnvmtl_translate",
                       "metal2vulkan", "nvmtl_cache_", "LLVMParseBitcode"):
            if needle in text:
                failures.append(f"{name} contains forbidden string {needle!r}")
    # Required contract tokens / integration point.
    for tok in ("NVMTL_AIR_CONSTANTS_BLOCK_ID", "nvmtl_air_constants_record",
                "nvmtl_air_constants_view_t", "resolve_prior", "value_base",
                "NVMTL_AIR_CONSTANTS_MAX_RECORDS", "NVMTL_AIR_CONSTANTS_MAX_ELEMENTS"):
        if tok not in mod_h:
            failures.append(f"header missing contract token {tok!r}")
    for tok in ("SETTYPE", "AGGREGATE", "DATA", "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC"):
        if tok not in mod_h:
            failures.append(f"header missing documentation token {tok!r}")
    # PR scope: only the five PR files may differ from the merged source tree.
    # In an archive/isolated copy without .git this scope audit is skipped.
    git_probe = run(["git", "rev-parse", "--is-inside-work-tree"], cwd=ROOT)
    if git_probe.returncode == 0 and git_probe.stdout.strip() == "true":
        changed = [x for x in run(["git", "diff", "--name-only"], cwd=ROOT)
                   .stdout.splitlines() if x.strip()]
        out_of_scope = sorted(set(changed) - set(PR_FILES))
        if out_of_scope:
            failures.append(f"out-of-scope tracked modifications: {out_of_scope}")
        untracked = [x for x in run(["git", "ls-files", "--others",
                                     "--exclude-standard"], cwd=ROOT)
                     .stdout.splitlines() if x.strip()]
        untracked_out = sorted(set(untracked) - set(PR_FILES))
        if untracked_out:
            failures.append(f"unexpected untracked files: {untracked_out}")
        summary["git_scope"] = {
            "tracked_modified": changed,
            "untracked": untracked,
            "scope_ok": not out_of_scope and not untracked_out,
        }
    else:
        summary["git_scope"] = {"skipped": "no git repository in isolated copy"}
    # Module object symbol audit.
    cc = shutil.which(CC) or CC
    obj = AUDIT / "nvmtl_air_constants.o"
    p = run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
             "-Isrc/nmplugin", "-c", "src/nmplugin/nvmtl_air_constants.c",
             "-o", str(obj)], cwd=combined)
    if p.returncode != 0:
        failures.append(f"module object compile: {p.stderr.strip()[:300]}")
    else:
        nm = shutil.which("nm") or "/usr/bin/nm"
        exports = []
        pg = run([nm, "-g", str(obj)], cwd=ROOT)
        for line in pg.stdout.splitlines():
            m = re.search(r"\s([TDSB])\s+(\S+)$", line)
            if m:
                exports.append(m.group(2))
        expected_exports = {
            "_nvmtl_air_constants_init",
            "_nvmtl_air_constants_record",
            "_nvmtl_air_constants_finalize",
        }
        if set(exports) != expected_exports:
            failures.append(f"module exports mismatch: {sorted(exports)}")
        unsafe = re.compile(
            r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|"
            r"metal2vulkan|nvmtl_translate|xlate_|dlopen|dlsym|posix_spawn|"
            r"air-opt|libLLVM")
        pu = run([nm, "-u", str(obj)], cwd=ROOT)
        undefined_syms = []
        for line in pu.stdout.splitlines():
            toks = line.split()
            if toks and toks[-1].startswith("_"):
                undefined_syms.append(toks[-1])
            if toks and toks[-1].startswith("_") and unsafe.search(toks[-1]):
                failures.append(f"forbidden undefined symbol: {toks[-1]}")
        extra_undef = sorted(set(undefined_syms) - ALLOWED_MEMORY_UNDEFINED)
        if extra_undef:
            failures.append(
                f"module object has non-memory undefined symbols: {extra_undef}")
        summary["symbols"] = {
            "module_exports": sorted(exports),
            "module_undefined": sorted(set(undefined_syms)),
            "allowed_memory_undefined": sorted(ALLOWED_MEMORY_UNDEFINED),
        }
        otool = shutil.which("otool") or "/usr/bin/otool"
        po = run([otool, "-L", str(obj)], cwd=ROOT)
        deps = [ln.strip().split(" (", 1)[0] for ln in po.stdout.splitlines()[1:]
                if ln.strip()]
        if deps:
            failures.append(f"module object has dynamic deps: {deps}")
    # Test binary dependency audit (normal binaries only; sanitizer runtimes
    # are test-only and still checked for forbidden substrings).
    deps_audit = {}
    for name in ("test_air_constants", "test_air_constants_replay",
                 "test_air_constants_asan", "test_air_constants_replay_asan"):
        b = AUDIT / name
        if not b.is_file():
            continue
        po = run([shutil.which("otool") or "/usr/bin/otool", "-L", str(b)], cwd=ROOT)
        deps = [ln.strip().split(" (", 1)[0] for ln in po.stdout.splitlines()[1:]
                if ln.strip()]
        bad = [d for d in deps if any(tok in d.lower() for tok in (
            "metal2vulkan", "libllvm", "vulkan", "radeon", "turnip",
            "libnvk", "libnvmtl_translate", "air-opt", "air-runtime"))]
        non_system = [d for d in deps if not (
            d.startswith("/usr/lib/") or d.startswith("/System/Library/") or
            d.startswith("@rpath/") or d.startswith("@loader_path/"))]
        deps_audit[name] = {"dependencies": deps, "forbidden": bad,
                            "non_system": non_system}
        if bad:
            failures.append(f"{name} forbidden deps: {bad}")
        if name in ("test_air_constants", "test_air_constants_replay") and non_system:
            failures.append(f"{name} non-system deps: {non_system}")
    summary["dependencies"] = deps_audit
    # Repository scripts: privacy and dependency audit.
    privacy = run(["python3", "-B", ".github/scripts/privacy_audit.py",
                   "--repo-root", str(ROOT), "--files", *PR_FILES], cwd=ROOT)
    summary["privacy_script"] = {
        "rc": privacy.returncode,
        "summary": (privacy.stdout.strip() or privacy.stderr.strip())[:400],
    }
    if privacy.returncode != 0:
        failures.append(f"privacy_audit failed: {summary['privacy_script']['summary']}")
    dep = run(["python3", "-B", "tools/audit_native_g2_dependencies.py",
               "--format", "json"], cwd=ROOT)
    try:
        dep_json = json.loads(dep.stdout)
    except Exception:
        dep_json = {}
    summary["repo_dependency_script"] = {
        "rc": dep.returncode,
        "ok": dep_json.get("ok"),
        "violations": dep_json.get("violations"),
        "scope_note": "repository source/recipe audit; new module audited separately above",
    }
    if dep.returncode != 0 or dep_json.get("ok") is not True or dep_json.get("violations"):
        failures.append("repository dependency audit failed")
    return failures


def main() -> int:
    try:
        os.nice(15)
    except OSError:
        pass
    AUDIT.mkdir(parents=True, exist_ok=True)
    summary: dict = {"schema": "nullarc-air-constants-audit/1",
                     "baseline": BASELINE}
    failures: list[str] = []
    try:
        combined = resolve_source_tree()
    except SystemExit as exc:
        print(str(exc), file=sys.stderr)
        return 2
    summary["combined_root"] = "worktree"
    summary["dependency_source"] = ("integrated main (prerequisites merged; "
                                    "no old-prerequisite overlay)")
    for rel in ("src/nmplugin/nvmtl_air_decode.c",
                "src/nmplugin/nvmtl_air_decode.h",
                "tests/test_air_decode_semantic.c",
                "tools/item330_air_corpus/air_corpus.py",
                "tools/item330_air_corpus/air_corpus_probe.c",
                "tools/item330_air_corpus/build_probe.sh",
                "tools/item330_air_corpus/manifest.json"):
        got = sha256_file(combined / rel)
        want = EXPECTED_DEP_SHA256[rel]
        if got != want:
            print(f"DRIFT: {rel} sha256 {got} != {want}", file=sys.stderr)
            return 2
    summary["dependency_hashes"] = {
        rel: EXPECTED_DEP_SHA256[rel] for rel in EXPECTED_DEP_SHA256
    }
    failures += verify_dependency_tamper_rejection(AUDIT, summary)
    failures += build_and_run_c(AUDIT, combined, summary)
    failures += run_existing_regressions(combined, summary)
    failures += run_replay(combined, AUDIT, summary)
    failures += source_and_symbol_audit(combined, summary)
    summary["failures"] = failures
    summary["ok"] = not failures
    (AUDIT / "summary.json").write_text(
        json.dumps(summary, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    if failures:
        for msg in failures:
            print(f"FAIL: {msg}", file=sys.stderr)
        print(f"test_air_constants.py: {len(failures)} violation(s)",
              file=sys.stderr)
        return 1
    print("test_air_constants.py: OK (unit normal+sanitizer+leaks, existing "
          "type-table/block13/bitstream/semantic regressions, real 187-sample "
          "block-11 replay + truncation selftest, source/symbol/dependency "
          "audit, privacy + repo dependency scripts, tamper negative; "
          "block-level only, not full-chain AIR decode success; CPU-only offline)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
