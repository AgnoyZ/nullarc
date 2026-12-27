#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Independent AIR CONSTANTS_BLOCK (block 11) decoder audit and regressions.

CPU-only, offline, single-threaded, nice 15. Verifies the recorded baseline
hashes and stops on drift, composes the missing prerequisite increments
(PR #290 tool, PR #293 block 13 / container decode, PR #295 type table) only
in an ignored independent build directory with hash verification, then:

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
AIR decode success. Nothing is committed, deployed, installed, rebooted or
dispatched to a GPU.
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

ROOT = pathlib.Path(__file__).resolve().parent.parent
BUILD = ROOT / "build" / "air_constants"
COMBINED = BUILD / "combined"
AUDIT = BUILD / "audit"
CC = os.environ.get("CC", "cc")

BASELINE = {
    "origin_main": "9e756b043781db7468b5de41de48da58b41ca3a8",
    "item336_pr": 293,
    "item336_commit": "576a72e48f2e2d2487ac34d4eb9f83ec3c1013a1",
    "item339_pr": 295,
    "item339_commit": "07b204107398ed1611794a928f5798a8b1826fc4",
    "item330_pr": 290,
    "item330_commit": "97ffc64f3c03ccdbbf5fc467625961ade77c1284",
}

EXPECTED_DEP_SHA256 = {
    "src/nmplugin/nvmtl_air_decode.c":
        "77bb11fcfab8942d9a017050bf97c42ef4b1901a7d5bf8fa070565d9157256cc",
    "src/nmplugin/nvmtl_air_decode.h":
        "af094edfaf8911fc729d3924b18e8a68d17cc0a499d6847008a0067a31ddad38",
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

OBSERVED_DRIFT: dict = {}

NEW_FILES = [
    "src/nmplugin/nvmtl_air_constants.c",
    "src/nmplugin/nvmtl_air_constants.h",
    "tests/test_air_constants.c",
    "tests/test_air_constants_replay.c",
    "tests/test_air_constants.py",
]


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


def git_archive(commit: str, paths: list[str], dest: pathlib.Path) -> None:
    args = ["git", "archive", "--format=tar", commit]
    if paths:
        args.extend(paths)
    p = subprocess.run(args, cwd=str(ROOT), stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE, check=False)
    if p.returncode != 0:
        raise RuntimeError(f"git archive {commit} failed: {p.stderr.decode()[:200]}")
    import io
    import tarfile
    with tarfile.open(fileobj=io.BytesIO(p.stdout)) as tf:
        tf.extractall(dest)


def check_refs_drift() -> tuple[list[str], dict | None]:
    """Fail on dependency-branch drift; report (but stay on recorded base for)
    origin/main moving during the task, as recorded precedent does."""
    deps = {
        "refs/remotes/origin/AgnoyZ/item336-air-block13": BASELINE["item336_commit"],
        "refs/remotes/origin/AgnoyZ/item339-air-type-table": BASELINE["item339_commit"],
        "refs/remotes/origin/AgnoyZ/item330-air-corpus": BASELINE["item330_commit"],
    }
    drift = []
    for ref, want in deps.items():
        p = git("rev-parse", "--verify", ref)
        got = p.stdout.strip() if p.returncode == 0 else ""
        if got != want:
            drift.append(f"{ref}: expected {want}, observed {got or 'missing'}")
    p = git("rev-parse", "--verify", "refs/remotes/origin/main")
    main_got = p.stdout.strip() if p.returncode == 0 else ""
    main_obs = None
    if main_got != BASELINE["origin_main"]:
        main_obs = {"recorded": BASELINE["origin_main"],
                    "observed": main_got or "missing",
                    "action": "stayed on recorded origin_main commit; not merged"}
    return drift, main_obs


def compose_dependencies() -> pathlib.Path:
    """Use the worktree if prerequisites are present, else compose in build/."""
    header = ROOT / "src" / "nmplugin" / "nvmtl_air_decode.h"
    if ("NVMTL_AIR_SEM_TYPE_STRUCT" in header.read_text(encoding="utf-8") and
            (ROOT / "tools" / "item330_air_corpus" / "air_corpus.py").is_file()):
        return ROOT
    drift, main_obs = check_refs_drift()
    if drift:
        raise SystemExit("DRIFT: " + "; ".join(drift))
    if main_obs:
        OBSERVED_DRIFT["origin_main"] = main_obs
    if COMBINED.exists():
        shutil.rmtree(COMBINED)
    COMBINED.mkdir(parents=True)
    git_archive(BASELINE["origin_main"], [], COMBINED)
    # PR #293 increment (item336 block 13 / container blocks + tests/docs).
    p293 = git("diff", f"{BASELINE['item336_commit']}^",
               BASELINE["item336_commit"], "--",
               "src/nmplugin/nvmtl_air_decode.c",
               "src/nmplugin/nvmtl_air_decode.h", binary=True)
    if p293.returncode != 0:
        raise RuntimeError("cannot produce item336 diff")
    (BUILD / "item336.patch").write_bytes(p293.stdout)
    r = run(["patch", "-p1", "--forward", "--batch", "-i",
             str(BUILD / "item336.patch")], cwd=COMBINED)
    if r.returncode != 0:
        raise RuntimeError(f"item336 patch failed: {r.stdout} {r.stderr}")
    # PR #295 increment; one hunk conflicts with the item336 SYMTAB/SYNC branch
    # addition in nv_sem_exit_block and is resolved deterministically below.
    p295 = git("diff", f"{BASELINE['item339_commit']}^",
               BASELINE["item339_commit"], "--",
               "src/nmplugin/nvmtl_air_decode.c",
               "src/nmplugin/nvmtl_air_decode.h",
               "tests/test_air_decode_semantic.c", binary=True)
    if p295.returncode != 0:
        raise RuntimeError("cannot produce item339 diff")
    (BUILD / "item339.patch").write_bytes(p295.stdout)
    r = run(["patch", "-p1", "--forward", "--batch", "-i",
             str(BUILD / "item339.patch")], cwd=COMBINED)
    rej = COMBINED / "src" / "nmplugin" / "nvmtl_air_decode.c.rej"
    if r.returncode != 0:
        if not rej.is_file():
            raise RuntimeError(f"item339 patch failed: {r.stdout} {r.stderr}")
        # Extract the added TYPE exit-block branch lines from the patch.
        text = p295.stdout.decode("utf-8", "replace").splitlines()
        added = []
        started = False
        for line in text:
            if not started and line.startswith("+") and \
                    "NV_BLOCK_TYPE" in line and "child->block_id" in line:
                started = True
            if started:
                if line.startswith("+"):
                    added.append(line[1:])
                else:
                    break
        if not added:
            raise RuntimeError("cannot locate item339 exit-block branch hunk")
        dec_c = COMBINED / "src" / "nmplugin" / "nvmtl_air_decode.c"
        body = dec_c.read_text(encoding="utf-8")
        anchor = "    } else if (child->block_id == NV_BLOCK_SYMTAB) {"
        if anchor not in body:
            raise RuntimeError("item339 merge anchor missing")
        body = body.replace(anchor, "\n".join(added) + "\n" + anchor, 1)
        dec_c.write_text(body, encoding="utf-8")
        rej.unlink()
        for extra in rej.parent.glob("*.orig"):
            extra.unlink()
    # #290 tool and prerequisite tests/docs from their recorded commits.
    git_archive(BASELINE["item330_commit"],
                ["tools/item330_air_corpus"], COMBINED)
    git_archive(BASELINE["item336_commit"],
                ["tests/test_item336_air_block13.c",
                 "tests/test_item336_air_block13.py",
                 "docs/item336-air-block13.md",
                 "docs/item336-air-block13-summary.json"], COMBINED)
    git_archive(BASELINE["item339_commit"],
                ["tests/test_item339_air_type_table.c",
                 "tests/test_item339_air_type_table.py",
                 "docs/item339-air-type-table.md",
                 "docs/item339-air-type-table-summary.json"], COMBINED)
    for rel, want in EXPECTED_DEP_SHA256.items():
        got = sha256_file(COMBINED / rel)
        if got != want:
            raise SystemExit(
                f"DRIFT: composed {rel} sha256 {got} != recorded {want}")
    # Overlay only the new module/tests; shared files stay from the baseline.
    for rel in ("src/nmplugin/nvmtl_air_constants.c",
                "src/nmplugin/nvmtl_air_constants.h",
                "tests/test_air_constants.c",
                "tests/test_air_constants_replay.c"):
        dst = COMBINED / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / rel, dst)
    return COMBINED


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
              "block-level only, full AIR decode remains rejected at block 10)")
        print("selftest:", json.dumps(selftest, sort_keys=True))
    return failures


def source_and_symbol_audit(combined: pathlib.Path, summary: dict) -> list[str]:
    failures: list[str] = []
    mod_c = (ROOT / "src/nmplugin/nvmtl_air_constants.c").read_text(encoding="utf-8")
    mod_h = (ROOT / "src/nmplugin/nvmtl_air_constants.h").read_text(encoding="utf-8")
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
    # Shared files must not be modified by this task.
    p = run(["git", "diff", "--name-only"], cwd=ROOT)
    changed = [x for x in p.stdout.splitlines() if x.strip()]
    if changed:
        failures.append(f"tracked files modified: {changed}")
    status = run(["git", "status", "--porcelain"], cwd=ROOT).stdout.splitlines()
    for line in status:
        rel = line[3:].strip() if len(line) > 3 else ""
        if line and not line.startswith("??"):
            failures.append(f"unexpected git status entry: {line}")
        elif rel and rel not in NEW_FILES:
            failures.append(f"unexpected untracked file: {rel}")
    # Module object symbol audit.
    cc = shutil.which(CC) or CC
    obj = AUDIT / "nvmtl_air_constants.o"
    p = run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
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
        for line in pu.stdout.splitlines():
            toks = line.split()
            if toks and toks[-1].startswith("_") and unsafe.search(toks[-1]):
                failures.append(f"forbidden undefined symbol: {toks[-1]}")
        summary["symbols"] = {
            "module_exports": sorted(exports),
            "module_undefined": sorted(
                line.split()[-1] for line in pu.stdout.splitlines()
                if line.split() and line.split()[-1].startswith("_")),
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
                   "--repo-root", str(ROOT), "--files", *NEW_FILES], cwd=ROOT)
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
    OBSERVED_DRIFT.clear()
    failures: list[str] = []
    try:
        combined = compose_dependencies()
    except SystemExit as exc:
        print(str(exc), file=sys.stderr)
        return 2
    summary["combined_root"] = ("worktree" if combined == ROOT else
                                "build/air_constants/combined")
    if OBSERVED_DRIFT:
        summary["observed_drift"] = dict(OBSERVED_DRIFT)
        for ref, obs in OBSERVED_DRIFT.items():
            print(f"DRIFT observed (reported, not merged): {ref} recorded "
                  f"{obs['recorded']} observed {obs['observed']}; "
                  f"action: {obs['action']}")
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
    # Module/tests are copied into the combined tree for header resolution.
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
          "audit, privacy + repo dependency scripts; block-level only, not "
          "full-chain AIR decode success; CPU-only offline)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
