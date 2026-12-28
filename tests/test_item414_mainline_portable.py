#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 414 mainline portable audit/functional test (test-only, pure CPU).

Maps the 17 item409 side-branch audit-gated tests onto mainline checks:
locks mainline constants module hashes + unwired boundary + build inputs +
layout + 7 decoder exports, regenerates the private vendored implementation
byte-for-byte from the pinned item409 reference fixture, runs the original 14
C test bodies against the candidate production private implementation with
original compile flags/counts (normal+ASAN/UBSan+leaks), and exercises the
tamper/replace/extra-wiring/layout-drift/unknown-input negatives.

Original 17 side-branch tests remain FAIL and are NOT counted as pass here.
"""
from __future__ import annotations
import hashlib, os, pathlib, re, shutil, subprocess, sys, tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
FIX = ROOT / "tests" / "item414_mainline_ref"
REF = FIX / "ref409"
TC = FIX / "tests_c"
CC = shutil.which("cc") or "cc"
COMMON = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-Isrc/nmplugin"]
ASAN = ["-O0", "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer"]
ASAN_ENV = {"ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}

MAIN_LOCK = {
 "src/nmplugin/nvmtl_air_constants.c": "f3832a6d4af2829a9abf005e0bbb58b1ceee0ed5f2c52a96b383f5bd5f8f246c",
 "src/nmplugin/nvmtl_air_constants.h": "b3fbbe51338238385b95620511e8e7f7fe759bcfc90124d4c8522e3c9f13daf8",
 "src/nmplugin/nvmtl_air_decode.c": "10ba2f354f7503137af71b7cb9043a2e04a0fbab7679b6a12eb9110098025046",
 "src/nmplugin/nvmtl_air_decode.h": "34ee97148227845e7dafe4d98418cd3f2eec50e2363d5ecd3c7c47531e45cb20",
 "src/nmplugin/nvmtl_air_gateway.c": "87245d96a8ee2cedf303c97168dc66b14f8b55dfd5f0cad858c2b0fbc722144c",
 "src/nmplugin/nvmtl_air_gateway.h": "a0b9ef7efcc04aeb0bd54488bc03e969ca36c0f4e22672327ab2bfc3c92ad1ef",
 "src/nmplugin/build.sh": "50820294f2f321d59e2ca79fe658833a23912693a84963adcc9914569aa1cbd3",
 "Makefile": "2f5f0e9b2be5a09d9e7855fbbe0a0cb521daf94be03d50a896987079c07f0249",
}
BASELINE_414_DEC_C = "6f3266f6cf0610ccfac9fb4cca175749a3967688c4006a11fc695588397da1e2"
BASELINE_414_DEC_H = "157f472f4401a8e66ed2f23aeea3d6b2e014a2d5d8e0559661dbf816678c7d73"
PROVENANCE_PATCHES = [
 ("tests/item414_call_audit_ref/patches/item439-relative-item414.patch",
  "28497ba25993d823f10e8ed2ddb9c4463a964f63e86ab3d2527fb9b86bec16e2"),
 ("tests/item414_call_audit_ref/patches/item479_440_source_file_name_prereq.patch",
  "1dff5a1512938c1b2dafefe12342cb4b02545d7fff94e7bf5d04157b7d91085a"),
 ("tests/item414_call_audit_ref/patches/item498_metadata_on_490combined.patch",
  "ad6af1a732511ccf9265b20a8b4949cc1734ce9cca16e37a87c3c1604ce7eff8"),
]
REF_LOCK = {
 "ref409/nvmtl_air_decode.c": "b430f25171840ad40dc8008b2f7fd91279f2d89ffbc906b0062eca1b1c567498",
 "ref409/nvmtl_air_decode.h": "1bf14727c03989930647591328445cd41ea487b8cba73ecd83fa1e889b082260",
 "ref409/nvmtl_air_constants.c": "4e99885553fef5da2af2946af3e3f32c17ab15e2eeb4e4b7fef1c1de4a7a5d70",
 "ref409/nvmtl_air_constants.h": "ccd99136f15ac01288fc06c16098de9cfa2e2c98bdace10b3fbaff99ed00c744",
}
FIX_HASHES = {
 "ref409/nvmtl_air_constants.c": "4e99885553fef5da2af2946af3e3f32c17ab15e2eeb4e4b7fef1c1de4a7a5d70",
 "ref409/nvmtl_air_constants.h": "ccd99136f15ac01288fc06c16098de9cfa2e2c98bdace10b3fbaff99ed00c744",
 "ref409/nvmtl_air_decode.c": "b430f25171840ad40dc8008b2f7fd91279f2d89ffbc906b0062eca1b1c567498",
 "ref409/nvmtl_air_decode.h": "1bf14727c03989930647591328445cd41ea487b8cba73ecd83fa1e889b082260",
 "tests_c/test_item357_air_module_constants.c": "c2c7c22a76ca771acfe491a9c4d77b282aeb78ad505d70125d65b10b471563e1",
 "tests_c/test_item360_air_metadata_kind.c": "038d9b395fb98c560e9bc9248d89cb0fba79dfccd1c741d6d0636f9e4f4d82c2",
 "tests_c/test_item363_air_metadata_strings.c": "e52a2835cc948628c3f2e76a0552ddc02808fa6f59166c1c8aa718e52aa3bae9",
 "tests_c/test_item365_air_metadata_index.c": "5fbf5c2d0aec37ab7ed2280e6c11be664dbc6c713f7e5cd1102e8518fbf6bbff",
 "tests_c/test_item367_air_metadata_node.c": "cd3685be48d57fdb3de908d16de604d77ad265865dd49a772a52de6c41aa3df2",
 "tests_c/test_item369_air_metadata_index_integration.c": "96fd9985e17c1a0bd832056d5c939acafa3e85b8db67e4f1af8bc8852ce387ed",
 "tests_c/test_item370_air_metadata_name.c": "bcf1d6af65505638e133cd934ae9f6cfb9ad1046af2c0175eb5f0fcbab20f445",
 "tests_c/test_item371_air_metadata_value.c": "f8f9edf3f93ab7dc798d219278181abd38399daf4f83246d604648cd2b200214",
 "tests_c/test_item372_air_metadata_node_pool.c": "4573415558a2461d82105c501a14f01e29d2c7fb9213b5f8e1bd1498134b1ffc",
 "tests_c/test_item373_air_operand_bundle_tags.c": "185f700d332c118019e91daf3058be6985b4eb9982063e5c5b17563e3a31a93d",
 "tests_c/test_item374_air_metadata_value.c": "cc08ecccc669a9daa738428c52545aff1817a37602f38e5a98ceeb5290e3972e",
 "tests_c/test_item375_air_function_constants.c": "93f60ec249a0f30e729abdd8a7d1baf22a2e7db9664cc7bff2cfde03579f0399",
 "tests_c/test_item380_air_named_metadata_zero.c": "bf53df9c77f372b6d65879528425fd1857ed72d9bb3acafe37aa243e1f518fd8",
 "tests_c/test_item383_air_gateway_rejection.c": "6f1ac258442e3c9e42d65a2a6b1b5e7a7569b2b07946ff5f75b7e72575575887"
}
EXPECTED_EXPORTS = {
 "_nvmtl_air_decode_scan", "_nvmtl_air_decode_status_str",
 "_nvmtl_air_decode_semantic", "_nvmtl_air_decode_semantic_ex",
 "_nvmtl_air_decode_to_text", "_nvmtl_air_decode_descriptor_parse",
 "_nvmtl_air_decode_descriptor_status_str",
}
ALLOWED_UNDEF = {
 "____chkstk_darwin", "___bzero", "___memcpy_chk", "___stack_chk_fail",
 "___stack_chk_guard", "_calloc", "_free", "_memchr", "_memcmp", "_memcpy",
 "_memset", "_strcmp", "_strlen", "_strncmp", "_strstr", "_vsnprintf",
}
MEMORY_UNDEF = {"_memcpy", "_memmove", "_memset", "_bzero", "___bzero",
                "___memset_chk", "___memcpy_chk", "___memmove_chk"}
ORIGINAL_17 = [
 "test_item373_air_operand_bundle_tags", "test_item370_air_metadata_name",
 "test_item371_air_metadata_value", "test_item374_air_metadata_value",
 "test_item372_air_metadata_node_pool", "test_item369_air_metadata_index_integration",
 "test_item365_air_metadata_index", "test_item363_air_metadata_strings",
 "test_item364_air_merge", "test_item366_air_metadata_integration",
 "test_item356_air_global_init_adapter", "test_item357_air_module_constants",
 "test_item360_air_metadata_kind", "test_item367_air_metadata_node",
 "test_item375_air_function_constants", "test_item380_air_named_metadata_zero",
 "test_item383_air_gateway_rejection",
]
FUNCTIONAL = {
 "test_item373_air_operand_bundle_tags": {"normal": 553, "asan": 553},
 "test_item370_air_metadata_name": {"normal": 634, "asan": 634},
 "test_item371_air_metadata_value": {"normal": 394, "asan": 394},
 "test_item374_air_metadata_value": {"normal": 481, "asan": 475, "asan_defs": ["-DITEM374_SANITIZER=1"]},
 "test_item372_air_metadata_node_pool": {"normal": 665, "asan": 659, "asan_defs": ["-DITEM372_SANITIZER=1"]},
 "test_item369_air_metadata_index_integration": {"normal": 219, "asan": 219},
 "test_item365_air_metadata_index": {"normal": 263, "asan": 263},
 "test_item363_air_metadata_strings": {"normal": 343, "asan": 343},
 "test_item357_air_module_constants": {"normal": 360, "asan": 360},
 "test_item360_air_metadata_kind": {"normal": 225, "asan": 225},
 "test_item367_air_metadata_node": {"normal": 538, "asan": 538},
 "test_item375_air_function_constants": {"normal": 188, "asan": 188},
 "test_item380_air_named_metadata_zero": {"normal": 628, "asan": 628},
 "test_item383_air_gateway_rejection": {"normal": 331, "asan": 331, "gateway": True},
}
ALLOC372 = {"alloc": 697, "alloc_asan": 691}
REUSED_PROVEN = {
 "test_item356_air_global_init_adapter":
   "item359 187-sample replay globals=1267 verifiable=640 non_executable=627 block_rejected=0 missing=0 type_mismatch=0",
 "test_item364_air_merge": "sample 9f2e4ea1d8bc rc=-22 block=12 rec=1 bit=191872; ea16c9dde978 rc=-18 block=15 bit=36096",
 "test_item366_air_metadata_integration": "sample 9f2e4ea1d8bc rc=-22 block=12 rec=1 bit=191872; ea16c9dde978 rc=-18 block=15 bit=36096",
}

checks = 0
failures = []


def sha(p):
    return hashlib.sha256(pathlib.Path(p).read_bytes()).hexdigest()


def check(cond, msg):
    global checks
    checks += 1
    if not cond:
        failures.append(msg)


def run(cmd, cwd=ROOT, env=None, timeout=300):
    e = dict(os.environ)
    if env:
        e.update(env)
    return subprocess.run([str(x) for x in cmd], cwd=str(cwd), env=e, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout)


def regenerate():
    def rename(s):
        s = s.replace("nvmtl_air_constants_", "nv_dconst_").replace("NVMTL_AIR_CONSTANTS_", "NV_DCONST_")
        s = s.replace("nvmtl_air_constants", "decoder-private constants").replace("NVMTL_AIR_CONSTANTS", "NV_DCONST")
        return s
    dh = (REF / "nvmtl_air_decode.h").read_text().replace("nvmtl_air_constants", "decoder-private constants").replace("NVMTL_AIR_CONSTANTS", "NV_DCONST")
    a = "#define NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS 56u"
    if "#define NVMTL_AIR_SEM_MAX_STRUCT_FIELDS" not in dh:
        dh = dh.replace(a, a + "\n/* Mainline compatibility alias preserved by item414 (same 56-field budget). */\n#define NVMTL_AIR_SEM_MAX_STRUCT_FIELDS 56u")
    dc = (REF / "nvmtl_air_decode.c").read_text()
    ch = rename((REF / "nvmtl_air_constants.h").read_text())
    cc = rename((REF / "nvmtl_air_constants.c").read_text())
    ch = re.sub(r"^\s*#\s*ifndef\s+NV_DCONST_H.*\n", "", ch, count=1, flags=re.M)
    ch = re.sub(r"^\s*#\s*define\s+NV_DCONST_H.*\n", "", ch, count=1, flags=re.M)
    ch = re.sub(r"^\s*#\s*endif[^\n]*NV_DCONST_H[^\n]*\n", "", ch, flags=re.M)
    ch = re.sub(r"^#\s*include\s+[<\"][^>\"]+[>\"]\s*\n", "", ch, flags=re.M)
    ch = ch.replace('#ifdef __cplusplus\nextern "C" {\n#endif\n', "").replace("#ifdef __cplusplus\n}\n#endif\n", "")
    cc = re.sub(r"^#\s*include\s+[<\"][^>\"]+[>\"]\s*\n", "", cc, flags=re.M)
    for fn in ("init", "record", "finalize"):
        ch = re.sub(rf"\bint\s+nv_dconst_{fn}\s*\(", f"static int nv_dconst_{fn}(", ch)
        cc = re.sub(rf"\bint\s+nv_dconst_{fn}\s*\(", f"static int nv_dconst_{fn}(", cc)
    line = '#include "nvmtl_air_constants.h"\n'
    pos = dc.find(line)
    assert pos != -1
    vend = ("#include <stddef.h>\n#include <stdint.h>\n#include <string.h>\n"
            "/* Vendored private copy of item409 constants parser logic (renamed/static;\n"
            " * mainline independent constants module remains untouched and unwired). */\n"
            + ch + "\n" + cc + "\n")
    return rename(dc[:pos]) + vend + rename(dc[pos + len(line):]), dh


def check_locks():
    for rel, want in MAIN_LOCK.items():
        check(sha(ROOT / rel) == want, f"mainline lock mismatch {rel}")
    for rel, want in REF_LOCK.items():
        check(sha(FIX / rel) == want, f"ref409 fixture lock mismatch {rel}")
    for rel, want in FIX_HASHES.items():
        check(sha(FIX / rel) == want, f"fixture hash mismatch {rel}")
    dec = (ROOT / "src/nmplugin/nvmtl_air_decode.c").read_text()
    dech = (ROOT / "src/nmplugin/nvmtl_air_decode.h").read_text()
    bsh = (ROOT / "src/nmplugin/build.sh").read_text()
    check("nvmtl_air_constants" not in dec and "nvmtl_air_constants" not in dech, "decoder must stay unwired")
    check("nvmtl_air_constants" not in bsh, "production build.sh must not compile constants module")
    chdr = (ROOT / "src/nmplugin/nvmtl_air_constants.h").read_text()
    for tok in ("NVMTL_AIR_CONSTANTS_MAX_RECORDS    400u", "NVMTL_AIR_CONSTANTS_MAX_CONSTANTS  384u",
                "NVMTL_AIR_CONSTANTS_MAX_SETTYPES   32u", "NVMTL_AIR_CONSTANTS_MAX_ELEMENTS   48u"):
        check(tok in chdr, f"mainline constants layout token missing: {tok}")
    for tok in ("MAX_PENDING", "MAX_GEP_INDICES", "MAX_GEP_DEPTH", "MAX_GEP_BYTES", "KIND_GEP", "resolve_prior_value"):
        check(tok not in chdr, f"side-branch extended constants token present in mainline header: {tok}")
    for tok in ("#define NVMTL_AIR_DECODE_CONTRACT_VERSION 1u", "#define NVMTL_AIR_SEM_MAX_BLOCKS         8u",
                "#define NVMTL_AIR_SEM_MAX_CONSTANTS      256u"):
        check(tok in dech, f"decoder layout/ABI token missing: {tok}")
    for tok in ("#define NV_DCONST_MAX_RECORDS    400u", "#define NV_DCONST_MAX_CONSTANTS  384u",
                "#define NV_DCONST_MAX_SETTYPES   32u", "#define NV_DCONST_MAX_ELEMENTS   48u",
                "#define NV_DCONST_MAX_PENDING    64u", "#define NV_DCONST_MAX_GEP_INDICES 16u",
                "#define NV_DCONST_MAX_GEP_DEPTH   32u", "#define NV_DCONST_MAX_GEP_BYTES   (1ULL << 32)"):
        check(tok in dec, f"private constants layout token missing: {tok}")


def check_object():
    bd = ROOT / "build"
    bd.mkdir(parents=True, exist_ok=True)
    td = pathlib.Path(tempfile.mkdtemp(prefix="portable_obj-", dir=str(bd)))
    try:
        obj = td / "nvmtl_air_decode.o"
        p = run(["nice", "-n", "15", CC] + COMMON + ["-c", "src/nmplugin/nvmtl_air_decode.c", "-o", str(obj)])
        check(p.returncode == 0, f"decoder object compile failed: {p.stderr[:200]}")
        if p.returncode == 0:
            ng = subprocess.run(["nm", "-g", str(obj)], text=True, stdout=subprocess.PIPE).stdout
            exports = set(re.findall(r"(?m)^[0-9A-Fa-f]+\s+[TDSB]\s+(\S+)\s*$", ng))
            check(exports == EXPECTED_EXPORTS, f"decoder exports mismatch: {sorted(exports)}")
            check(not any("constants" in s or "nv_dconst" in s for s in exports), "private/constants symbol leaked")
            nu = subprocess.run(["nm", "-u", str(obj)], text=True, stdout=subprocess.PIPE).stdout
            undef = {l.split()[-1] for l in nu.splitlines() if l.strip()}
            check(undef == ALLOWED_UNDEF, f"decoder undefined symbols mismatch: {sorted(undef)}")
            ot = subprocess.run(["otool", "-L", str(obj)], text=True, stdout=subprocess.PIPE).stdout.splitlines()[1:]
            deps = [x.strip().split(" (")[0] for x in ot if x.strip()]
            check(deps == [], f"decoder object has dynamic deps: {deps}")
    finally:
        shutil.rmtree(td, ignore_errors=True)


def regenerate_converged():
    """Regenerate 414 baseline from ref409 and replay pinned 439 -> 440 -> 498 increments."""
    base_c, base_h = regenerate()
    if hashlib.sha256(base_c.encode()).hexdigest() != BASELINE_414_DEC_C:
        return None, None
    if hashlib.sha256(base_h.encode()).hexdigest() != BASELINE_414_DEC_H:
        return None, None
    bd = ROOT / "build"
    bd.mkdir(parents=True, exist_ok=True)
    td = pathlib.Path(tempfile.mkdtemp(prefix="portable_regen-", dir=str(bd)))
    try:
        (td / "src" / "nmplugin").mkdir(parents=True)
        (td / "src" / "nmplugin" / "nvmtl_air_decode.c").write_text(base_c)
        (td / "src" / "nmplugin" / "nvmtl_air_decode.h").write_text(base_h)
        for rel, want in PROVENANCE_PATCHES:
            pp = ROOT / rel
            if sha(pp) != want:
                return None, None
            # Apply only src/nmplugin hunks so test files are not needed in temp dir.
            lines = pp.read_text().splitlines(keepends=True)
            filt = []
            keep = False
            for line in lines:
                if line.startswith("--- "):
                    keep = ("src/nmplugin/" in line)
                if keep:
                    filt.append(line)
            p = subprocess.run(["nice", "-n", "15", "patch", "-p1", "--forward", "--batch"],
                               cwd=str(td), input="".join(filt), text=True,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
            if p.returncode != 0:
                return None, None
        return ((td / "src" / "nmplugin" / "nvmtl_air_decode.c").read_text(),
                (td / "src" / "nmplugin" / "nvmtl_air_decode.h").read_text())
    finally:
        shutil.rmtree(td, ignore_errors=True)


def check_regen():
    exp_c, exp_h = regenerate_converged()
    cand_c = (ROOT / "src/nmplugin/nvmtl_air_decode.c").read_text()
    cand_h = (ROOT / "src/nmplugin/nvmtl_air_decode.h").read_text()
    check(exp_c is not None and cand_c == exp_c,
          "private implementation does not match byte-for-byte 409->414->439->440->498 regeneration")
    check(exp_h is not None and cand_h == exp_h,
          "decoder header does not match byte-for-byte 409->414->439->440->498 regeneration")


def run_functional():
    bd = ROOT / "build"
    bd.mkdir(parents=True, exist_ok=True)
    if not shutil.which("leaks"):
        check(False, "leaks tool unavailable")
        return
    for test, cfg in FUNCTIONAL.items():
        td = pathlib.Path(tempfile.mkdtemp(prefix="portable_fn-", dir=str(bd)))
        try:
            tc = TC / f"{test}.c"
            extra = [str(ROOT / "src/nmplugin/nvmtl_air_gateway.c")] if cfg.get("gateway") else []
            for mode in ("normal", "asan"):
                flags = COMMON + (ASAN if mode == "asan" else []) + (cfg.get("asan_defs", []) if mode == "asan" else [])
                binp = td / f"{test}_{mode}"
                srcs = [str(tc), str(ROOT / "src/nmplugin/nvmtl_air_decode.c"),
                        str(ROOT / "src/nmplugin/nvmtl_air_constants.c")] + extra
                p = run(["nice", "-n", "15", CC] + flags + srcs + ["-o", str(binp)])
                check(p.returncode == 0, f"{test} {mode} compile failed: {p.stderr[:180]}")
                if p.returncode:
                    continue
                cache = td / f"cache_{mode}"
                cache.mkdir()
                args = [str(binp)] + ([str(cache)] if cfg.get("gateway") else [])
                r = run(["nice", "-n", "15"] + args, env=ASAN_ENV if mode == "asan" else None)
                check(r.returncode == 0 and f"{test}: OK" in r.stdout,
                      f"{test} {mode} run failed rc={r.returncode} {r.stdout[-120:]} {r.stderr[-120:]}")
                m = re.search(r"\((\d+) checks", r.stdout)
                checks_n = int(m.group(1)) if m else None
                check(checks_n == cfg[mode], f"{test} {mode} checks {checks_n} != {cfg[mode]}")
                if cfg.get("gateway"):
                    fail_dirs = [x.name for x in cache.iterdir() if x.name.startswith("fail_")]
                    ns = list(cache.glob("*/"))
                    files = [x for x in ns[0].iterdir() if x.is_file()] if len(ns) == 1 else []
                    check(not fail_dirs and len(ns) == 1 and len(files) == 1 and files[0].suffix == ".airgw",
                          f"{test} {mode} cache shape failure")
                if mode == "normal":
                    lp = run(["leaks", "--atExit", "--", str(binp)], timeout=240)
                    check(lp.returncode == 0 and "0 leaks for 0 total leaked bytes" in lp.stdout,
                          f"{test} leaks failed rc={lp.returncode}")
            if test == "test_item372_air_metadata_node_pool":
                for mode in ("alloc", "alloc_asan"):
                    san = mode.endswith("asan")
                    extra = ASAN if san else []
                    deco = td / f"dec_{mode}.o"
                    csto = td / f"cst_{mode}.o"
                    to = td / f"test_{mode}.o"
                    binp = td / f"{test}_{mode}"
                    p1 = run(["nice", "-n", "15", CC] + COMMON + extra + ["-Dcalloc=item372_test_calloc", "-Dfree=item372_test_free", "-c", "src/nmplugin/nvmtl_air_decode.c", "-o", str(deco)])
                    p2 = run(["nice", "-n", "15", CC] + COMMON + extra + ["-c", "src/nmplugin/nvmtl_air_constants.c", "-o", str(csto)])
                    defs = ["-DITEM372_SANITIZER=1"] if san else []
                    p3 = run(["nice", "-n", "15", CC] + COMMON + extra + defs + ["-DITEM372_ALLOC_HOOK", "-c", str(tc), "-o", str(to)])
                    check(p1.returncode == 0 and p2.returncode == 0 and p3.returncode == 0, f"{test} {mode} hook compile failed")
                    if p1.returncode or p2.returncode or p3.returncode:
                        continue
                    pl = run(["nice", "-n", "15", CC] + extra + [str(to), str(deco), str(csto), "-o", str(binp)])
                    check(pl.returncode == 0, f"{test} {mode} link failed")
                    if pl.returncode:
                        continue
                    r = run(["nice", "-n", "15", str(binp)], env=ASAN_ENV if san else None)
                    check(r.returncode == 0 and "alloc hook: OK" in r.stdout, f"{test} {mode} run failed")
                    m = re.search(r"\((\d+) checks", r.stdout)
                    cn = int(m.group(1)) if m else None
                    check(cn == ALLOC372[mode], f"{test} {mode} checks {cn} != {ALLOC372[mode]}")
                    if mode == "alloc":
                        lp = run(["leaks", "--atExit", "--", str(binp)], timeout=240)
                        check(lp.returncode == 0 and "0 leaks for 0 total leaked bytes" in lp.stdout, f"{test} leaks_alloc failed")
        finally:
            shutil.rmtree(td, ignore_errors=True)


def scan_unwired(root):
    failures = []
    src = pathlib.Path(root) / "src" / "nmplugin"
    for p in sorted(src.iterdir()):
        if not p.is_file() or p.suffix not in (".c", ".h", ".m", ".mm"):
            continue
        rel = p.relative_to(root).as_posix()
        text = p.read_text(encoding="utf-8", errors="replace")
        if rel not in ("src/nmplugin/nvmtl_air_constants.c", "src/nmplugin/nvmtl_air_constants.h") and "nvmtl_air_constants" in text:
            failures.append(f"constants module must stay unwired; production file references it: {p.name}")
    return failures


def run_negatives():
    bd = ROOT / "build"
    bd.mkdir(parents=True, exist_ok=True)
    base_c = (ROOT / "src/nmplugin/nvmtl_air_decode.c").read_text()
    tam = base_c.replace("#define NV_DCONST_MAX_SETTYPES   32u", "#define NV_DCONST_MAX_SETTYPES   0u", 1)
    check(tam != base_c, "private constants tamper marker missing")
    exp_c, _ = regenerate_converged()
    check(exp_c is not None and tam != exp_c, "tampered private constants not detected by byte regeneration")
    td = pathlib.Path(tempfile.mkdtemp(prefix="portable_neg-", dir=str(bd)))
    try:
        tam_c = td / "tampered_decode.c"
        tam_c.write_text(tam)
        binp = td / "tamper_test"
        p = run(["nice", "-n", "15", CC] + COMMON + [str(TC / "test_item357_air_module_constants.c"), str(tam_c), str(ROOT / "src/nmplugin/nvmtl_air_constants.c"), "-o", str(binp)])
        check(p.returncode == 0, f"tampered private test compile failed: {p.stderr[:160]}")
        if p.returncode == 0:
            r = run(["nice", "-n", "15", str(binp)])
            check(r.returncode != 0, "tampered private constants functional test was not rejected")
        drift = base_c.replace("#define NV_DCONST_MAX_PENDING    64u", "#define NV_DCONST_MAX_PENDING    63u", 1)
        check(drift != base_c and drift != exp_c, "layout drift not detected")
    finally:
        shutil.rmtree(td, ignore_errors=True)
    check(scan_unwired(ROOT) == [], "candidate unexpectedly fails unwired scan")
    wr = pathlib.Path(tempfile.mkdtemp(prefix="portable_wire-", dir=str(bd)))
    try:
        (wr / "src" / "nmplugin").mkdir(parents=True)
        wired = base_c.replace('#include "nvmtl_air_decode.h"', '#include "nvmtl_air_decode.h"\n#include "nvmtl_air_constants.h"', 1)
        (wr / "src" / "nmplugin" / "nvmtl_air_decode.c").write_text(wired)
        wf = scan_unwired(wr)
        check(any("constants module must stay unwired; production file references it: nvmtl_air_decode.c" in x for x in wf),
              f"extra wiring negative not rejected: {wf}")
    finally:
        shutil.rmtree(wr, ignore_errors=True)
    rp = pathlib.Path(tempfile.mkdtemp(prefix="portable_replace-", dir=str(bd)))
    try:
        (rp / "src" / "nmplugin").mkdir(parents=True)
        shutil.copy2(REF / "nvmtl_air_constants.c", rp / "src" / "nmplugin" / "nvmtl_air_constants.c")
        shutil.copy2(REF / "nvmtl_air_constants.h", rp / "src" / "nmplugin" / "nvmtl_air_constants.h")
        check(sha(rp / "src" / "nmplugin" / "nvmtl_air_constants.c") != MAIN_LOCK["src/nmplugin/nvmtl_air_constants.c"],
              "replaced module hash lock did not differ")
        obj = rp / "consts.o"
        pc = run(["nice", "-n", "15", CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", "-I", str(rp / "src" / "nmplugin"), "-I", str(ROOT / "src" / "nmplugin"), "-c", str(rp / "src" / "nmplugin" / "nvmtl_air_constants.c"), "-o", str(obj)])
        check(pc.returncode == 0, f"replaced constants compile failed: {pc.stderr[:160]}")
        if pc.returncode == 0:
            nu = subprocess.run(["nm", "-u", str(obj)], text=True, stdout=subprocess.PIPE).stdout
            syms = {l.split()[-1] for l in nu.splitlines() if l.strip()}
            check(bool(syms - MEMORY_UNDEF), f"replaced constants module unexpectedly passed memory-only audit: {sorted(syms)}")
    finally:
        shutil.rmtree(rp, ignore_errors=True)
    up = pathlib.Path(tempfile.mkdtemp(prefix="portable_unknown-", dir=str(bd)))
    try:
        probe_src = up / "probe.c"
        probe_src.write_text(
            '#include <stdio.h>\n#include <stdlib.h>\n#include <stdint.h>\n#include "nvmtl_air_decode.h"\n'
            'int main(int argc, char **argv) {\n'
            '    if (argc != 2) return 2;\n'
            '    FILE *f=fopen(argv[1],"rb"); if(!f) return 3;\n'
            '    uint8_t buf[4096]; size_t n=fread(buf,1,sizeof buf,f); fclose(f);\n'
            '    nvmtl_air_decode_info_t info; nvmtl_air_sem_module_t mod; nvmtl_air_decode_error_t err;\n'
            '    int rc=nvmtl_air_decode_semantic_ex(buf,n,1u,&info,&mod,&err);\n'
            '    printf("rc=%d status=%d\\n", rc, err.status);\n'
            '    return (rc != 0) ? 0 : 1;\n'
            '}\n')
        probe = up / "probe"
        p = run(["nice", "-n", "15", CC] + COMMON + [str(probe_src), "src/nmplugin/nvmtl_air_decode.c", "-o", str(probe)])
        check(p.returncode == 0, f"unknown probe compile failed: {p.stderr[:160]}")
        if p.returncode == 0:
            for i, data in enumerate((b"not-a-bitcode-input", b"BC\xc0\xde" + b"\x00" * 7, b"\xde\xc0\x17\x0b" + b"\x00" * 31)):
                fp = up / f"unknown_{i}.bin"
                fp.write_bytes(data)
                r = run(["nice", "-n", "15", str(probe), str(fp)])
                check(r.returncode == 0, f"unknown input {i} not rejected: {r.stdout.strip()}")
    finally:
        shutil.rmtree(up, ignore_errors=True)


def main():
    try:
        os.nice(15)
    except OSError:
        pass
    check(len(ORIGINAL_17) == 17 and len(set(ORIGINAL_17)) == 17, "original 17 mapping count")
    check(len(set(FUNCTIONAL) | set(REUSED_PROVEN)) == 17, "17 functional/reused coverage")
    check_locks()
    check_regen()
    check_object()
    run_functional()
    run_negatives()
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        print(f"test_item414_mainline_portable: FAIL ({len(failures)} failures / {checks} checks)", file=sys.stderr)
        return 1
    print(f"test_item414_mainline_portable: OK ({checks} checks; 17 side-branch audit gates mapped to mainline; "
          f"original_17_pass_count=0; 14 functional entries + 3 reused proven lines; negatives rejected; CPU-only)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
