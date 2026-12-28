#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 390 runner: independent read-only bounded AIR descriptor parser.

Builds/runs the hand-authored fixture test (normal + ASAN/UBSan + leaks) and
the real-corpus sample probe over the report-listed fixed manifest. Verifies
typed position/generated 9-operand descriptors, 5-operand RT0, parameter-1
return, DATA role classification, presence masks, failures zeroing results,
truncated input rejection and rejection without cache publication.

CPU-only, offline, nice 15. No GPU/Vulkan/LLVM/network/system mutation.
"""
from __future__ import annotations

import hashlib
import json
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
AUDIT = ROOT / "build" / "item390" / "audit"
CC = os.environ.get("CC", "cc")
SAMPLE_SHA = "3931db714f9e774895628a61c41fbaa9adc5f11e778ebb3ba4fc884689132707"
SAMPLE_DIGEST = "323640d96cc64fe1b2d9dc8239e3217ce1bbe91b1fc330066354112ac4f21c5b"
def _manifest_path() -> pathlib.Path:
    override = os.environ.get("ITEM390_SAMPLE_RAW", "").strip()
    if override:
        return pathlib.Path(override)
    return (ROOT.parents[2] / "kokanee" / "build" / "integration" /
            "analysis" / "sample_raw.json")


MANIFEST = _manifest_path()


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def run(cmd, cwd=ROOT, timeout=600, env=None):
    e = os.environ.copy()
    if env:
        e.update(env)
    return subprocess.run([str(c) for c in cmd], cwd=str(cwd), text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          timeout=timeout, env=e, errors="replace")


def build_sample_bundle(out: pathlib.Path) -> int:
    entries = json.loads(MANIFEST.read_text(encoding="utf-8"))
    if len(entries) != 187:
        raise RuntimeError(f"manifest entry count {len(entries)} != 187")
    shas = sorted(e["air_sha"] for e in entries)
    if len(set(shas)) != 187:
        raise RuntimeError("manifest SHAs are not unique")
    digest = hashlib.sha256("".join(shas).encode()).hexdigest()
    if digest != SAMPLE_DIGEST:
        raise RuntimeError(f"sample digest {digest} != {SAMPLE_DIGEST}")
    cache: dict[str, bytes] = {}
    out.parent.mkdir(parents=True, exist_ok=True)
    index = None
    with out.open("wb") as f:
        f.write(b"NACONST1")
        f.write(struct.pack("<I", len(entries)))
        for i, e in enumerate(entries):
            p = e["path"]
            if p not in cache:
                cache[p] = pathlib.Path(p).read_bytes()
            blob = cache[p][e["raw_off"]:e["raw_off"] + e["raw_size"]]
            if hashlib.sha256(blob).hexdigest() != e["air_sha"]:
                raise RuntimeError("raw AIR SHA mismatch")
            if e["air_sha"] == SAMPLE_SHA:
                index = i
            f.write(struct.pack("<I", len(blob)))
            f.write(blob)
    if index is None:
        raise RuntimeError("sample 3931db71 not in manifest")
    return index


def main() -> int:
    try:
        os.nice(15)
    except OSError:
        pass
    failures: list[str] = []
    checks = None

    # Static contract: no sample special-casing in the parser/test C source,
    # no loader/LLVM/Vulkan/environment calls in the new C test source.
    parser_c = read("src/nmplugin/nvmtl_air_decode.c")
    parser_h = read("src/nmplugin/nvmtl_air_decode.h")
    test_c = read("tests/test_item390_air_descriptor.c")
    probe_c = read("evidence/probe/item390_descriptor_probe.c")
    for label, text in (("decoder", parser_c), ("header", parser_h),
                        ("test_c", test_c), ("probe", probe_c)):
        for needle in ("3931db71", "SkyLight", "SimpleColorFragment"):
            if needle in text:
                failures.append(f"{label} must not special-case {needle!r}")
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
    if "nvmtl_air_decode_descriptor_parse" not in parser_c or \
       "nvmtl_air_decode_descriptor_parse" not in parser_h:
        failures.append("descriptor parser declaration/implementation missing")

    AUDIT.mkdir(parents=True, exist_ok=True)
    cc = shutil.which(CC) or CC
    common = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
              "-Isrc/nmplugin", "-Itests"]
    sources = ["tests/test_item390_air_descriptor.c",
               "src/nmplugin/nvmtl_air_decode.c",
               "src/nmplugin/nvmtl_air_constants.c",
               "src/nmplugin/nvmtl_air_gateway.c"]
    name = "test_item390_air_descriptor"
    marker = "test_item390_air_descriptor: OK"
    modes = (
        ([], name, "normal", None),
        (["-O0", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
          "-fno-omit-frame-pointer"], name + "_asan", "sanitizer",
         {"ASAN_OPTIONS": "detect_leaks=0",
          "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}),
    )
    for extra, outname, label, env in modes:
        binp = AUDIT / outname
        proc = run([cc] + common + extra + sources + ["-o", str(binp)])
        if proc.returncode != 0:
            failures.append(f"{label} compile failed: {proc.stderr.strip()[:800]}")
            continue
        with tempfile.TemporaryDirectory(prefix="item390-cache-") as td:
            proc = run([str(binp), td], env=env, timeout=300)
            if proc.returncode != 0 or marker not in proc.stdout:
                failures.append(f"{label} run failed rc={proc.returncode}: "
                                f"{proc.stdout.strip()[-500:]} {proc.stderr.strip()[-800:]}")
            else:
                m = re.search(r"\((\d+) checks", proc.stdout)
                if m:
                    checks = int(m.group(1))
            if any(pathlib.Path(td).iterdir()):
                failures.append(f"{label} failure case published cache entries")
    leaks = shutil.which("leaks")
    if leaks and (AUDIT / name).is_file():
        with tempfile.TemporaryDirectory(prefix="item390-leaks-") as td:
            proc = run([leaks, "--atExit", "--", str(AUDIT / name), td], timeout=300)
            if proc.returncode != 0 or "0 leaks for 0 total leaked bytes" not in proc.stdout:
                failures.append(f"leaks check failed: rc={proc.returncode} "
                                f"{proc.stdout[-400:]} {proc.stderr[-200:]}")

    # Real-corpus sample probe.
    bundle = AUDIT / "samples_item363.bin"
    try:
        sample_index = build_sample_bundle(bundle)
    except Exception as exc:  # noqa: BLE001
        failures.append(f"sample bundle unavailable: {exc}")
        sample_index = None
    if sample_index is not None:
        probe_bin = AUDIT / "item390_descriptor_probe"
        proc = run([cc] + common + ["evidence/probe/item390_descriptor_probe.c",
                                    "src/nmplugin/nvmtl_air_decode.c",
                                    "src/nmplugin/nvmtl_air_constants.c",
                                    "-o", str(probe_bin)])
        if proc.returncode != 0:
            failures.append(f"probe compile failed: {proc.stderr.strip()[:800]}")
        else:
            def probe(mode: str):
                return run([str(probe_bin), str(bundle), str(sample_index),
                            "1", mode], timeout=120)

            p = probe("none")
            expected_lines = [
                "mode=none parse_rc=0(ok)",
                "parse_ok=1 stage=3 entry=air.fragment inputs=2 outputs=1 "
                "return_kind=3 return_value_id=14 return_param_index=1 "
                "return_type_id=10 return_param_type_id=10 data_count=1 "
                "field_mask=0x1c7ff",
                "IN[0] role=1 param=0 slot=0 meta=55 nops=9 builtin=1 "
                "sem=air.position builtin_name=air.position gen=0 gen_name= "
                "interp=1 persp=2 type=float4 ptid=10 tid=10 arg=pos unused=1",
                "mask=0x7ef",
                "IN[1] role=2 param=1 slot=1 meta=56 nops=9 builtin=0 "
                "sem=air.fragment_input builtin_name= gen=1 "
                "gen_name=generated(5colorDv4_f) interp=1 persp=1 type=float4 "
                "ptid=10 tid=10 arg=color unused=0",
                "mask=0x3f7",
                "OUT[0] role=1 slot=0 rt=0 has_aux=1 aux=0 meta=53 nops=5 "
                "builtin=0 sem=air.render_target gen=0 gen_name= type=float4 "
                "tid=10 has_arg=0 arg= mask=0x4187",
                "DATA[0] const=10 vid=12 type=14 elem_type=0 elem_count=3 "
                "bw=96 role=1 flag=SDK Version behavior=2 meta=28 "
                "mask=0x10106 elems=26,7,1",
            ]
            if p.returncode != 0:
                failures.append(f"sample probe none rc={p.returncode}: {p.stderr[-300:]}")
            for line in expected_lines:
                if line not in p.stdout:
                    failures.append(f"sample probe missing expected line: {line!r}")

            expectations = {
                "drop_input_order": ("-9", "result_zeroed=1"),
                "drop_module_flags": ("-2", "result_zeroed=1"),
                "wrong_index_type": ("-3", "result_zeroed=1"),
                "duplicate_field": ("-4", "result_zeroed=1"),
                "out_of_range_ref": ("-5", "result_zeroed=1"),
                "truncate_descriptor": ("-2", "result_zeroed=1"),
                "rt_out_of_range": ("-5", "result_zeroed=1"),
            }
            for mode, (rc_code, zeroed) in expectations.items():
                mp = probe(mode)
                if mp.returncode == 0:
                    failures.append(f"sample mutation {mode} unexpectedly accepted")
                    continue
                if f"parse_rc={rc_code}(" not in mp.stdout or zeroed not in mp.stdout:
                    failures.append(f"sample mutation {mode} unexpected output: "
                                    f"{mp.stdout.strip()[:300]}")
            sp = probe("swap_return_param")
            if sp.returncode != 0 or "return_param_index=0" not in sp.stdout:
                failures.append(f"return substitution probe failed: {sp.stdout.strip()[:300]}")
            tp = probe("truncate_air")
            if tp.returncode != 0 or "decode_rc=-" not in tp.stdout or \
               "status=0" in tp.stdout:
                failures.append(f"truncated AIR probe failed: {tp.stdout.strip()[:300]}")

    if failures:
        for msg in failures:
            print(f"FAIL: {msg}", file=sys.stderr)
        print(f"test_item390_air_descriptor.py: {len(failures)} violation(s)",
              file=sys.stderr)
        return 1
    print(f"test_item390_air_descriptor.py: OK ({checks} checks normal + "
          "AddressSanitizer/UBSan + leaks; real sample typed descriptors/masks/"
          "param-1 return/DATA role; input swap, wrong index type, duplicate/"
          "missing fields, interpolation, out-of-range, truncation and zeroed "
          "failure results; CPU-only offline)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
