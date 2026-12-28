#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 393 runner: offline read-only bounded descriptor audit validator.

Builds/runs the hand-authored fixture test (normal + ASAN/UBSan + leaks) and
the real-corpus sample probe over the report-listed fixed manifest. Verifies:
proven 4-op RT0 permission, 5-op structural-only with unknown secondary i32,
non-zero secondary, swapped roles/binding, wrong type, duplicate binding,
illegal reference, truncation, read-only/zeroed failures, and the real fixed
sample's two i32 metadata/constant trace vs the SDK Version DATA constant.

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
WORK = ROOT / "build_probe" / "tests_item393"
CC = os.environ.get("CC", "cc")
SAMPLE_SHA = "3931db714f9e774895628a61c41fbaa9adc5f11e778ebb3ba4fc884689132707"
SAMPLE_DIGEST = "323640d96cc64fe1b2d9dc8239e3217ce1bbe91b1fc330066354112ac4f21c5b"
def _manifest_path() -> pathlib.Path:
    override = os.environ.get("ITEM393_SAMPLE_RAW", "").strip()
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
        raise RuntimeError("fixed sample not in manifest")
    return index


def main() -> int:
    try:
        os.nice(15)
    except OSError:
        pass
    failures: list[str] = []
    checks = None

    # Static contract: no sample special-casing, no loader/env/LLVM/Vulkan calls.
    parser_c = read("src/nmplugin/nvmtl_air_decode.c")
    parser_h = read("src/nmplugin/nvmtl_air_decode.h")
    test_c = read("tests/test_item393_air_descriptor_audit.c")
    probe_c = read("evidence/probe/item393_audit_probe.c")
    validator_c = read("evidence/probe/item393_validator.c")
    validator_h = read("evidence/probe/item393_validator.h")
    for label, text in (("decoder", parser_c), ("header", parser_h),
                        ("test_c", test_c), ("probe", probe_c),
                        ("validator_c", validator_c), ("validator_h", validator_h)):
        for needle in ("3931db71", "SkyLight", "SimpleColorFragment"):
            if needle in text:
                failures.append(f"{label} must not special-case {needle!r}")
    for label, text in (("test_c", test_c), ("probe", probe_c),
                        ("validator_c", validator_c)):
        for bad, pat in (
            ("dlopen", r"\bdlopen\s*\("), ("dlsym", r"\bdlsym\s*\("),
            ("posix_spawn", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
            ("popen/system", r"\b(?:popen|system)\s*\("),
            ("getenv", r"\b(?:getenv|setenv|unsetenv)\s*\("),
            ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
            ("Vulkan call", r"\b(?:vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*)\s*\("),
        ):
            if re.search(pat, text):
                failures.append(f"{label} must not contain {bad}")
    for sym in ("nvmtl_air_decode_descriptor_parse",
                "nvmtl_item393_validate"):
        where = parser_h + validator_h
        if sym not in where:
            failures.append(f"missing declaration for {sym}")
    if "nvmtl_item393_validate" not in validator_c:
        failures.append("validator implementation missing")

    WORK.mkdir(parents=True, exist_ok=True)
    cc = shutil.which(CC) or CC
    common = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
              "-Isrc/nmplugin", "-Itests", "-Ievidence/probe"]
    sources = ["evidence/probe/item393_validator.c",
               "src/nmplugin/nvmtl_air_decode.c",
               "src/nmplugin/nvmtl_air_constants.c"]
    # C fixture test (normal + ASAN/UBSan + leaks).
    name = "test_item393_air_descriptor_audit"
    marker = "test_item393_air_descriptor_audit: OK"
    modes = (
        ([], name, "normal", None),
        (["-O0", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
          "-fno-omit-frame-pointer"], name + "_asan", "sanitizer",
         {"ASAN_OPTIONS": "detect_leaks=0",
          "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}),
    )
    for extra, outname, label, env in modes:
        binp = WORK / outname
        proc = run([cc] + common + extra + ["tests/test_item393_air_descriptor_audit.c"] +
                   sources + ["-o", str(binp)])
        if proc.returncode != 0:
            failures.append(f"C test {label} compile failed: {proc.stderr.strip()[:800]}")
            continue
        proc = run([str(binp)], env=env, timeout=300)
        if proc.returncode != 0 or marker not in proc.stdout:
            failures.append(f"C test {label} run failed rc={proc.returncode}: "
                            f"{proc.stdout.strip()[-500:]} {proc.stderr.strip()[-800:]}")
        else:
            m = re.search(r"\((\d+) checks", proc.stdout)
            if m:
                checks = int(m.group(1))
    leaks = shutil.which("leaks")
    if leaks and (WORK / name).is_file():
        proc = run([leaks, "--atExit", "--", str(WORK / name)], timeout=300)
        if proc.returncode != 0 or "0 leaks for 0 total leaked bytes" not in proc.stdout:
            failures.append(f"leaks check failed: rc={proc.returncode} "
                            f"{proc.stdout[-400:]} {proc.stderr[-200:]}")

    # Probe (normal + ASAN/UBSan) on fixed sample real-corpus trace.
    bundle = WORK / "samples_item363.bin"
    try:
        sample_index = build_sample_bundle(bundle)
        sha = hashlib.sha256(bundle.read_bytes()).hexdigest()
        if sha != "d2fec04bd35ba15eeea51e3a24d5ae05ed2747f933e1b44a10350be0ae100c24":
            failures.append(f"sample bundle sha mismatch {sha}")
    except Exception as exc:  # noqa: BLE001
        failures.append(f"sample bundle unavailable: {exc}")
        sample_index = None
    if sample_index is not None:
        probe_src = ["evidence/probe/item393_audit_probe.c"] + sources
        for extra, outname, label, env in (
            ([], "item393_audit_probe", "probe-normal", None),
            (["-O0", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
              "-fno-omit-frame-pointer"], "item393_audit_probe_asan", "probe-sanitizer",
             {"ASAN_OPTIONS": "detect_leaks=0",
              "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}),
        ):
            probe_bin = WORK / outname
            proc = run([cc] + common + extra + probe_src + ["-o", str(probe_bin)])
            if proc.returncode != 0:
                failures.append(f"{label} compile failed: {proc.stderr.strip()[:800]}")
                continue
            def probe(mode: str):
                return run([str(probe_bin), "--bundle", str(bundle),
                            str(sample_index), "1", mode], env=env, timeout=120)

            p = probe("none")
            if p.returncode != 0:
                failures.append(f"{label} none rc={p.returncode}: {p.stderr[-300:]}")
            expected_lines = [
                "DECODE rc=0 status=0 bit_offset=24800 records_seen=140 blocks_total=15",
                "PARSE rc=0(ok) zeroed=0",
                "MOD stage=3 entry=air.fragment inputs=2 outputs=1 return_kind=3 "
                "return_value_id=14 return_param_index=1 return_type_id=10 "
                "return_param_type_id=10 data_count=1",
                "OUT[0] role=1 slot=0 rt=0 has_aux=1 aux=0 meta=53 nops=5 "
                "sem=air.render_target type=float4 tid=10 has_arg=0 arg= mask=0x4187",
                "RTRACE[0] ordinal=0 desc_meta=MD[53] nops=5",
                "  OP[0]=MD[14] kind=1 str=\"air.render_target\"",
                "  OP[1]=MD[36] kind=2 vtype=0 vid=10 vtype_kind=1 vtype_bits=32 "
                "valkind=2 valtype=0 validx=8 cidx=8 ckind=2 ctype=0 cwidth=32 "
                "cbits=0 csigned=0 cexec=1 crec=2",
                "  OP[2]=MD[36] kind=2 vtype=0 vid=10 vtype_kind=1 vtype_bits=32 "
                "valkind=2 valtype=0 validx=8 cidx=8 ckind=2 ctype=0 cwidth=32 "
                "cbits=0 csigned=0 cexec=1 crec=2",
                "  OP[3]=MD[15] kind=1 str=\"air.arg_type_name\"",
                "  OP[4]=MD[16] kind=1 str=\"float4\"",
                "BINDING[0] ordinal=0 rt_md=MD[36] rt_const=8 rt_val=0 "
                "aux_present=1 aux_md=MD[36] aux_const=8 aux_val=0 "
                "op1_op2_same_md=1",
                "SDK const=10 md_value=MD[28] type=14 elem_type=0 elem_count=3 "
                "bw=96 elems=26,7,1",
                "SDKCHAIN named=llvm.module.flags ref=MD[38] op0=MD[27] kind=2 "
                "vtype=0 vid=2 vtype_kind=1 vtype_bits=32 valkind=2 valtype=0 "
                "validx=0 cidx=0 ckind=1 ctype=0 cwidth=32 cbits=2 csigned=2 "
                "cexec=1 crec=4 op1=\"SDK Version\" op2=MD[28] const=10 "
                "elem_count=3 elems=26,7,1",
                "AUDIT[none] structure=valid consistency=1 exec_permitted=0 "
                "rt_shape_permitted=0 secondary_present=1 secondary_value=0 "
                "secondary_known=0 binding_mismatch=0 inputs_proven=0 "
                "return_proven=0 data_present=1 any_sdk_data_ref=0 "
                "sdk_data_const=10 deny=secondary_i32_unproven,"
                "rt_shape_not_proven,inputs_not_proven,"
                "return_form_not_proven,module_data_unrepresented",
            ]
            for line in expected_lines:
                if line not in p.stdout:
                    failures.append(f"{label} missing expected line: {line!r}")

            expectations = {
                "wrong_type": ("PARSE rc=-3(", "zeroed=1", "structure=invalid"),
                "illegal_ref": ("PARSE rc=-5(", "zeroed=1", "structure=invalid"),
                "truncate_descriptor": ("PARSE rc=-2(", "zeroed=1", "structure=invalid"),
            }
            for mode, needles in expectations.items():
                mp = probe(mode)
                if mp.returncode != 0:
                    failures.append(f"{label} {mode} rc={mp.returncode}")
                for needle in needles:
                    if needle not in mp.stdout:
                        failures.append(f"{label} {mode} missing {needle!r}: "
                                        f"{mp.stdout.strip()[:300]}")
            mp = probe("nonzero_aux")
            for needle in ("structure=valid", "secondary_value=1",
                           "exec_permitted=0", "deny=secondary_i32_unproven"):
                if mp.returncode != 0 or needle not in mp.stdout:
                    failures.append(f"{label} nonzero_aux missing {needle!r}: "
                                    f"{mp.stdout.strip()[:300]}")
            mp = probe("swap_rt_aux")
            for needle in ("structure=valid", "binding_mismatch=1",
                           "op1_op2_same_md=0", "rt_const=1 rt_val=1",
                           "exec_permitted=0"):
                if mp.returncode != 0 or needle not in mp.stdout:
                    failures.append(f"{label} swap_rt_aux missing {needle!r}: "
                                    f"{mp.stdout.strip()[:300]}")
            tp = probe("truncate_air")
            if tp.returncode != 0 or "DECODE rc=-16" not in tp.stdout or \
               "PARSE rc=0" in tp.stdout:
                failures.append(f"{label} truncate_air unexpected: {tp.stdout.strip()[:300]}")

    if failures:
        for msg in failures:
            print(f"FAIL: {msg}", file=sys.stderr)
        print(f"test_item393_air_descriptor_audit.py: {len(failures)} violation(s)",
              file=sys.stderr)
        return 1
    print(f"test_item393_air_descriptor_audit.py: OK ({checks} checks normal + "
          "AddressSanitizer/UBSan + leaks; proven 4-op RT0 permitted vs 5-op "
          "structural-only unknown secondary; non-zero secondary, swapped "
          "roles/binding, wrong type, duplicate binding, illegal reference, "
          "truncation, read-only, zeroed failures; real sample two-i32 "
          "MD[36]/C[8] trace distinct from SDK Version DATA C[10]/MD[28]; "
          "CPU-only offline)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
