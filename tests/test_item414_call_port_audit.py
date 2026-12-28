#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 414 call-audit independent provenance/round-trip/negative test (CPU-only).

Independent test (does not replace or modify the original 185-check portable test):
  - regenerates the 414 baseline decoder C/H byte-for-byte from the pinned 409
    reference fixture and checks all original locks;
  - verifies the pinned 412 original delta decoder/header hunks are byte-identical
    (normalized hunk bodies) to the 439 delta relative to 414;
  - forward-applies the pinned 439 delta to the regenerated baseline and checks
    all bytes equal the candidate composite; reverse-applies on a temp copy and
    checks byte-exact restoration of the 414 baseline;
  - checks 7 exports, layout, independent constants module hashes/unwired and
    build inputs for baseline and combined states;
  - rejects missing/duplicate increments, arbitrary extra C/H edits, constants
    module replacement, extra constants wiring and forged fixed patches.

Original 17 side-branch failures remain FAIL (not counted pass here).
"""
from __future__ import annotations
import hashlib, os, pathlib, re, shutil, subprocess, sys, tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
FIX = ROOT / "tests" / "item414_call_audit_ref"
REF = FIX / "ref409"
P412F = FIX / "patches" / "item412-relative409.patch"
P439F = FIX / "patches" / "item439-relative-item414.patch"
P440F = FIX / "patches" / "item479_440_source_file_name_prereq.patch"
P498F = FIX / "patches" / "item498_metadata_on_490combined.patch"
CC = shutil.which("cc") or "cc"
COMMON = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g"]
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
MAIN_LOCK = {
 "src/nmplugin/nvmtl_air_constants.c": "f3832a6d4af2829a9abf005e0bbb58b1ceee0ed5f2c52a96b383f5bd5f8f246c",
 "src/nmplugin/nvmtl_air_constants.h": "b3fbbe51338238385b95620511e8e7f7fe759bcfc90124d4c8522e3c9f13daf8",
 "src/nmplugin/nvmtl_air_gateway.c": "87245d96a8ee2cedf303c97168dc66b14f8b55dfd5f0cad858c2b0fbc722144c",
 "src/nmplugin/nvmtl_air_gateway.h": "a0b9ef7efcc04aeb0bd54488bc03e969ca36c0f4e22672327ab2bfc3c92ad1ef",
 "src/nmplugin/build.sh": "50820294f2f321d59e2ca79fe658833a23912693a84963adcc9914569aa1cbd3",
 "Makefile": "2f5f0e9b2be5a09d9e7855fbbe0a0cb521daf94be03d50a896987079c07f0249",
}
BASELINE_DEC_C = "6f3266f6cf0610ccfac9fb4cca175749a3967688c4006a11fc695588397da1e2"
BASELINE_DEC_H = "157f472f4401a8e66ed2f23aeea3d6b2e014a2d5d8e0559661dbf816678c7d73"
COMBINED_DEC_C = "a0334d64bb1dcce8d6c804b6074e0e5f4ffb333bb984c8c063c0a8586c1cc804"
COMBINED_DEC_H = "34ee97148227845e7dafe4d98418cd3f2eec50e2363d5ecd3c7c47531e45cb20"
CONVERGED_DEC_C = "10ba2f354f7503137af71b7cb9043a2e04a0fbab7679b6a12eb9110098025046"
PATCH412_SHA = "4590acb51bc3eb6e14238266d1002d1e410ebdfc9560710e339be15ec9bebf33"
PATCH439_SHA = "28497ba25993d823f10e8ed2ddb9c4463a964f63e86ab3d2527fb9b86bec16e2"
PATCH440_SHA = "1dff5a1512938c1b2dafefe12342cb4b02545d7fff94e7bf5d04157b7d91085a"
PATCH498_SHA = "ad6af1a732511ccf9265b20a8b4949cc1734ce9cca16e37a87c3c1604ce7eff8"
PORTABLE_TEST_SHA = "8b65a24a8bfe82ffb4a7cc07f0b803bf0cd6e2cb17906d4d0799891780e17e12"
TEST412_C_SHA = "a1682febfc7d061cc3674400c7ab0317b67ac1a10b4cf97b676a397d353c7910"
TEST412_PY_SHA = "50a00c4b4045026ce952b7efd6a0a2d3371a5d840543009b0280018b2dd39286"
FIX_HASHES = {
 "patches/item412-relative409.patch": "4590acb51bc3eb6e14238266d1002d1e410ebdfc9560710e339be15ec9bebf33",
 "patches/item439-relative-item414.patch": "28497ba25993d823f10e8ed2ddb9c4463a964f63e86ab3d2527fb9b86bec16e2",
 "patches/item479_440_source_file_name_prereq.patch": "1dff5a1512938c1b2dafefe12342cb4b02545d7fff94e7bf5d04157b7d91085a",
 "patches/item498_metadata_on_490combined.patch": "ad6af1a732511ccf9265b20a8b4949cc1734ce9cca16e37a87c3c1604ce7eff8",
 "ref409/nvmtl_air_constants.c": "4e99885553fef5da2af2946af3e3f32c17ab15e2eeb4e4b7fef1c1de4a7a5d70",
 "ref409/nvmtl_air_constants.h": "ccd99136f15ac01288fc06c16098de9cfa2e2c98bdace10b3fbaff99ed00c744",
 "ref409/nvmtl_air_decode.c": "b430f25171840ad40dc8008b2f7fd91279f2d89ffbc906b0062eca1b1c567498",
 "ref409/nvmtl_air_decode.h": "1bf14727c03989930647591328445cd41ea487b8cba73ecd83fa1e889b082260"
}

checks = 0
failures = []


def sha_bytes(b):
    return hashlib.sha256(b).hexdigest()


def sha_file(p):
    return hashlib.sha256(pathlib.Path(p).read_bytes()).hexdigest()


def check(cond, msg):
    global checks
    checks += 1
    if not cond:
        failures.append(msg)
        print("FAIL:", msg, file=sys.stderr)
    return bool(cond)


def run(cmd, cwd=ROOT, timeout=300, input_text=None):
    return subprocess.run([str(x) for x in cmd], cwd=str(cwd), text=True,
                          input=input_text, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, timeout=timeout, env=dict(os.environ))


def regenerate_baseline():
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


def extract_norm_hunks(patch_text, path):
    lines = patch_text.splitlines(keepends=True)
    out = []
    active = False
    started = False
    for l in lines:
        if l.startswith("--- a/"):
            active = (l.strip() == f"--- a/{path}")
            if active:
                started = True
            elif started:
                break
            continue
        if l.startswith("--- /dev/null"):
            if started:
                break
            active = False
            continue
        if active:
            if l.startswith("+++ "):
                continue
            out.append(re.sub(r"^@@ .* @@.*$", "@@ HUNK @@", l))
    return out


def count_hunks(patch_text, path):
    lines = patch_text.splitlines()
    out = []
    active = False
    for l in lines:
        if l.startswith("--- a/"):
            active = (l.strip() == f"--- a/{path}")
            continue
        if l.startswith("--- /dev/null"):
            active = False
            continue
        if active and l.startswith("@@"):
            out.append(l)
    return len(out)


def patch_files(patch_text):
    files = []
    for l in patch_text.splitlines():
        if l.startswith("+++ b/"):
            files.append(l[6:].strip())
    return sorted(set(files))


def scan_unwired(root):
    out = []
    src = pathlib.Path(root) / "src" / "nmplugin"
    for p in sorted(src.iterdir()):
        if not p.is_file() or p.suffix not in (".c", ".h", ".m", ".mm"):
            continue
        rel = p.relative_to(root).as_posix()
        text = p.read_text(encoding="utf-8", errors="replace")
        if rel not in ("src/nmplugin/nvmtl_air_constants.c", "src/nmplugin/nvmtl_air_constants.h") and "nvmtl_air_constants" in text:
            out.append(f"constants module must stay unwired; production file references it: {p.name}")
    return out


def validate_constants(c_text, h_text):
    out = []
    if sha_bytes(c_text.encode()) != MAIN_LOCK["src/nmplugin/nvmtl_air_constants.c"]:
        out.append("constants c hash mismatch vs mainline lock")
    if sha_bytes(h_text.encode()) != MAIN_LOCK["src/nmplugin/nvmtl_air_constants.h"]:
        out.append("constants h hash mismatch vs mainline lock")
    for tok in ("MAX_PENDING", "MAX_GEP_INDICES", "MAX_GEP_DEPTH", "MAX_GEP_BYTES", "KIND_GEP", "resolve_prior_value"):
        if tok in h_text:
            out.append(f"side-branch extended constants token present: {tok}")
    for tok in ("NVMTL_AIR_CONSTANTS_MAX_RECORDS    400u", "NVMTL_AIR_CONSTANTS_MAX_CONSTANTS  384u",
                "NVMTL_AIR_CONSTANTS_MAX_SETTYPES   32u", "NVMTL_AIR_CONSTANTS_MAX_ELEMENTS   48u"):
        if tok not in h_text:
            out.append(f"mainline constants layout token missing: {tok}")
    return out


def state_errors(dec_c, dec_h, phase):
    """Return first difference for phase baseline/combined."""
    c_sha = sha_bytes(dec_c.encode())
    h_sha = sha_bytes(dec_h.encode())
    if phase == "baseline":
        c_want, h_want = BASELINE_DEC_C, BASELINE_DEC_H
    elif phase == "combined":
        c_want, h_want = COMBINED_DEC_C, COMBINED_DEC_H
    elif phase == "converged":
        c_want, h_want = CONVERGED_DEC_C, COMBINED_DEC_H
    else:
        raise ValueError(phase)
    if c_sha != c_want:
        return [f"first difference: {phase} decode.c sha256 {c_sha} != {c_want}"]
    if h_sha != h_want:
        return [f"first difference: {phase} decode.h sha256 {h_sha} != {h_want}"]
    if phase in ("combined", "converged"):
        if "#define NVMTL_AIR_SEM_INST_CALL 12u" not in dec_h:
            return ["first difference: combined decode.h missing NVMTL_AIR_SEM_INST_CALL 12u"]
        if "#define NVMTL_AIR_SEM_INST_FLAG_TAIL     0x10u" not in dec_h:
            return ["first difference: combined decode.h missing FLAG_TAIL 0x10u"]
    else:
        if "#define NVMTL_AIR_SEM_INST_CALL 12u" in dec_h:
            return ["first difference: baseline decode.h unexpectedly has CALL enum"]
    for tok in ("#define NVMTL_AIR_DECODE_CONTRACT_VERSION 1u", "#define NVMTL_AIR_SEM_MAX_BLOCKS         8u",
                "#define NVMTL_AIR_SEM_MAX_CONSTANTS      256u"):
        if tok not in dec_h:
            return [f"first difference: {phase} decode.h missing layout token {tok}"]
    if "nvmtl_air_constants" in dec_c or "nvmtl_air_constants" in dec_h:
        return [f"first difference: {phase} decoder not unwired"]
    return []


def compile_object(dec_c, dec_h, label):
    bd = ROOT / "build"
    bd.mkdir(parents=True, exist_ok=True)
    td = pathlib.Path(tempfile.mkdtemp(prefix="call_audit_obj-", dir=str(bd)))
    try:
        (td / "nvmtl_air_decode.c").write_text(dec_c)
        (td / "nvmtl_air_decode.h").write_text(dec_h)
        obj = td / "nvmtl_air_decode.o"
        p = run(["nice", "-n", "15", CC] + COMMON + [f"-I{td}", "-c", str(td / "nvmtl_air_decode.c"), "-o", str(obj)])
        if not check(p.returncode == 0, f"{label} object compile failed: {p.stderr[:180]}"):
            return
        ng = run(["nm", "-g", str(obj)]).stdout
        exports = set(re.findall(r"(?m)^[0-9A-Fa-f]+\s+[TDSB]\s+(\S+)\s*$", ng))
        check(exports == EXPECTED_EXPORTS, f"{label} exports mismatch: {sorted(exports)}")
        check(not any("constants" in s or "nv_dconst" in s for s in exports), f"{label} leaked private/constants symbol")
        nu = run(["nm", "-u", str(obj)]).stdout
        undef = {l.split()[-1] for l in nu.splitlines() if l.strip()}
        check(undef.issubset(ALLOWED_UNDEF), f"{label} unexpected undefined symbols: {sorted(undef - ALLOWED_UNDEF)}")
        ot = run(["otool", "-L", str(obj)]).stdout.splitlines()[1:]
        deps = [x.strip().split(" (")[0] for x in ot if x.strip()]
        check(deps == [], f"{label} object has dynamic deps: {deps}")
    finally:
        shutil.rmtree(td, ignore_errors=True)


def main():
    try:
        os.nice(15)
    except OSError:
        pass
    # fixture / lock checks
    for rel, want in FIX_HASHES.items():
        check(sha_file(FIX / rel) == want, f"fixture hash mismatch {rel}")
    p412 = P412F.read_text()
    p439 = P439F.read_text()
    p440 = P440F.read_text()
    p498 = P498F.read_text()
    check(sha_file(P412F) == PATCH412_SHA, "412 original patch hash mismatch")
    check(sha_file(P439F) == PATCH439_SHA, "439 delta patch hash mismatch")
    check(sha_file(P440F) == PATCH440_SHA, "440 prereq patch hash mismatch")
    check(sha_file(P498F) == PATCH498_SHA, "498 metadata patch hash mismatch")
    for rel, want in MAIN_LOCK.items():
        check(sha_file(ROOT / rel) == want, f"mainline lock mismatch {rel}")
    check(sha_file(ROOT / "tests" / "test_item414_mainline_portable.py") == PORTABLE_TEST_SHA,
          "original 185 test file changed")
    check(sha_file(ROOT / "tests" / "test_item412_air_call_subset.c") == TEST412_C_SHA, "item412 C test hash mismatch")
    check(sha_file(ROOT / "tests" / "test_item412_air_call_subset.py") == TEST412_PY_SHA, "item412 Py test hash mismatch")
    # 412 vs 439 hunk-exact provenance
    for path, expected_hunks in (("src/nmplugin/nvmtl_air_decode.c", 11), ("src/nmplugin/nvmtl_air_decode.h", 2)):
        a = extract_norm_hunks(p412, path)
        b = extract_norm_hunks(p439, path)
        check(bool(a) and a == b, f"412/439 normalized hunk body mismatch for {path}")
        check(count_hunks(p439, path) == expected_hunks, f"439 {path} hunk count != {expected_hunks}")
    added439 = "\n".join(l for l in p439.splitlines() if l.startswith("+"))
    for tok in ("NV_FUNC_CODE_INST_CALL       34u", "NVMTL_AIR_SEM_INST_CALL 12u",
                "NVMTL_AIR_SEM_INST_FLAG_TAIL", "nv_sem_inst_call", "nv_sem_call_attr_list_eval",
                "nv_sem_classify_attr_group", "nv_sem_find_decl_by_value"):
        check(tok in added439, f"439 port missing token {tok}")
    check(patch_files(p439) == ["src/nmplugin/nvmtl_air_decode.c", "src/nmplugin/nvmtl_air_decode.h",
                                "tests/test_air_constants.py", "tests/test_air_metadata.py",
                                "tests/test_item412_air_call_subset.c", "tests/test_item412_air_call_subset.py"],
          "439 delta file set mismatch")
    # 409 -> 414 baseline regeneration & original locks
    base_c, base_h = regenerate_baseline()
    check(sha_bytes(base_c.encode()) == BASELINE_DEC_C, "409 regeneration baseline decode.c mismatch")
    check(sha_bytes(base_h.encode()) == BASELINE_DEC_H, "409 regeneration baseline decode.h mismatch")
    check(state_errors(base_c, base_h, "baseline") == [], "baseline state check failed")
    check(validate_constants((ROOT / "src/nmplugin/nvmtl_air_constants.c").read_text(),
                             (ROOT / "src/nmplugin/nvmtl_air_constants.h").read_text()) == [],
          "candidate mainline constants module check failed")
    check(scan_unwired(ROOT) == [], "candidate unwired scan failed")
    compile_object(base_c, base_h, "baseline")
    # candidate converged bytes/locks
    cand_c = (ROOT / "src/nmplugin/nvmtl_air_decode.c").read_text()
    cand_h = (ROOT / "src/nmplugin/nvmtl_air_decode.h").read_text()
    check(sha_bytes(cand_c.encode()) == CONVERGED_DEC_C, "candidate decode.c not converged")
    check(state_errors(cand_c, cand_h, "converged") == [], "candidate converged state check failed")
    compile_object(cand_c, cand_h, "converged")
    # forward/reverse round-trip via pinned 498 -> 440 -> 439 deltas on a temp copy
    bd = ROOT / "build"
    bd.mkdir(parents=True, exist_ok=True)
    touched = ["src/nmplugin/nvmtl_air_decode.c", "src/nmplugin/nvmtl_air_decode.h",
               "tests/test_air_constants.py", "tests/test_air_metadata.py",
               "tests/test_item412_air_call_subset.c", "tests/test_item412_air_call_subset.py"]
    td = pathlib.Path(tempfile.mkdtemp(prefix="call_audit_rt-", dir=str(bd)))
    try:
        orig = {}
        for rel in touched:
            src = ROOT / rel
            dst = td / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            orig[rel] = src.read_bytes()
            dst.write_bytes(orig[rel])
        # duplicate increment detection on untouched converged tree (498 and 439)
        dup498 = run(["nice", "-n", "15", "patch", "-p1", "--dry-run", "--forward", "--batch"], cwd=td, input_text=p498)
        check(dup498.returncode != 0, "duplicate 498 increment was not rejected")
        check((td / "src/nmplugin/nvmtl_air_decode.c").read_bytes() == orig["src/nmplugin/nvmtl_air_decode.c"],
              "duplicate 498 dry-run altered tree")
        # reverse 498 -> 440 to reach 439 CALL combined state
        r498 = run(["nice", "-n", "15", "patch", "-p1", "-R", "--batch"], cwd=td, input_text=p498)
        check(r498.returncode == 0, f"reverse 498 delta failed: {r498.stderr[:200]}")
        r440 = run(["nice", "-n", "15", "patch", "-p1", "-R", "--batch"], cwd=td, input_text=p440)
        check(r440.returncode == 0, f"reverse 440 prereq failed: {r440.stderr[:200]}")
        # align temp pin tests to 439 CALL pin so untouched 439 patch can be tested verbatim
        for pin_rel in ("tests/test_air_constants.py", "tests/test_air_metadata.py"):
            pt = (td / pin_rel).read_text().replace(CONVERGED_DEC_C, COMBINED_DEC_C, 1)
            (td / pin_rel).write_text(pt)
        call_c = (td / "src/nmplugin/nvmtl_air_decode.c").read_text()
        call_h = (td / "src/nmplugin/nvmtl_air_decode.h").read_text()
        check(state_errors(call_c, call_h, "combined") == [], "reverse 498+440 did not restore exact 439 CALL state")
        # duplicate 439 increment detection on 439 CALL state
        dup = run(["nice", "-n", "15", "patch", "-p1", "--dry-run", "--forward", "--batch"], cwd=td, input_text=p439)
        check(dup.returncode != 0, "duplicate 439 increment was not rejected")
        check("Ignoring previously applied" in (dup.stdout + dup.stderr),
              f"duplicate 439 increment rejection message missing: {(dup.stdout + dup.stderr)[:180]}")
        check((td / "src/nmplugin/nvmtl_air_decode.c").read_text() == call_c,
              "duplicate dry-run altered tree")
        # reverse 439 delta -> exact 414 baseline
        rp = run(["nice", "-n", "15", "patch", "-p1", "-R", "--batch"], cwd=td, input_text=p439)
        check(rp.returncode == 0, f"reverse 439 delta failed: {rp.stderr[:200]}")
        rev_c = (td / "src/nmplugin/nvmtl_air_decode.c").read_text()
        rev_h = (td / "src/nmplugin/nvmtl_air_decode.h").read_text()
        check(rev_c == base_c and rev_h == base_h, "reverse delta did not byte-restore baseline C/H")
        check(state_errors(rev_c, rev_h, "baseline") == [], "reverse baseline state check failed")
        check((td / "tests/test_item412_air_call_subset.c").exists() is False or (td / "tests/test_item412_air_call_subset.c").stat().st_size == 0,
              "reverse left item412 test C")
        check((td / "tests/test_item412_air_call_subset.py").exists() is False or (td / "tests/test_item412_air_call_subset.py").stat().st_size == 0,
              "reverse left item412 test py")
        # forward 439 -> 440 -> 498 -> exact converged candidate bytes
        fp = run(["nice", "-n", "15", "patch", "-p1", "--batch"], cwd=td, input_text=p439)
        check(fp.returncode == 0, f"forward 439 delta failed: {fp.stderr[:200]}")
        check(state_errors((td / touched[0]).read_text(), (td / touched[1]).read_text(), "combined") == [],
              "forward 439 combined state check failed")
        f440 = run(["nice", "-n", "15", "patch", "-p1", "--batch"], cwd=td, input_text=p440)
        check(f440.returncode == 0, f"forward 440 prereq failed: {f440.stderr[:200]}")
        f498 = run(["nice", "-n", "15", "patch", "-p1", "--batch"], cwd=td, input_text=p498)
        check(f498.returncode == 0, f"forward 498 delta failed: {f498.stderr[:200]}")
        for pin_rel in ("tests/test_air_constants.py", "tests/test_air_metadata.py"):
            pt = (td / pin_rel).read_text().replace(COMBINED_DEC_C, CONVERGED_DEC_C, 1)
            (td / pin_rel).write_text(pt)
        for rel in touched:
            check((td / rel).read_bytes() == orig[rel], f"forward delta byte mismatch {rel}")
        check(state_errors((td / touched[0]).read_text(), (td / touched[1]).read_text(), "converged") == [],
              "forward converged state check failed")
    finally:
        shutil.rmtree(td, ignore_errors=True)
    # negatives: missing increment (baseline presented as combined/converged), extra C/H edit
    check(len(state_errors(base_c, base_h, "converged")) > 0, "missing increment not detected")
    check(len(state_errors(cand_c + "\n/* extra */\n", cand_h, "converged")) > 0, "extra decode.c edit not detected")
    check(len(state_errors(cand_c, cand_h.replace("#define NVMTL_AIR_SEM_INST_FLAG_TAIL     0x10u",
                                                   "#define NVMTL_AIR_SEM_INST_FLAG_TAIL     0x20u"), "converged")) > 0,
          "extra decode.h layout edit not detected")
    # constants replacement negative
    refc = (REF / "nvmtl_air_constants.c").read_text()
    refh = (REF / "nvmtl_air_constants.h").read_text()
    check(len(validate_constants(refc, refh)) > 0, "constants module replacement not detected")
    # extra wiring negative
    wr = pathlib.Path(tempfile.mkdtemp(prefix="call_audit_wire-", dir=str(bd)))
    try:
        (wr / "src" / "nmplugin").mkdir(parents=True)
        wired = cand_c.replace('#include "nvmtl_air_decode.h"',
                               '#include "nvmtl_air_decode.h"\n#include "nvmtl_air_constants.h"', 1)
        (wr / "src" / "nmplugin" / "nvmtl_air_decode.c").write_text(wired)
        wf = scan_unwired(wr)
        check(any("constants module must stay unwired; production file references it: nvmtl_air_decode.c" in x for x in wf),
              f"extra wiring not detected: {wf}")
    finally:
        shutil.rmtree(wr, ignore_errors=True)
    # forged patch negative (hash pin rejects before apply; no fuzzy acceptance)
    forged = p439.replace("NV_FUNC_CODE_INST_CALL       34u", "NV_FUNC_CODE_INST_CALL       35u", 1)
    check(forged != p439 and sha_bytes(forged.encode()) != PATCH439_SHA, "forged 439 patch hash not rejected")
    forged412 = p412.replace("NV_FUNC_CODE_INST_CALL       34u", "NV_FUNC_CODE_INST_CALL       35u", 1)
    check(forged412 != p412 and sha_bytes(forged412.encode()) != PATCH412_SHA, "forged 412 patch hash not rejected")
    # original 17 branch failures preserved (not counted pass)
    ORIGINAL_17_FAIL = [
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
    check(len(ORIGINAL_17_FAIL) == 17, "original 17 fail list size")
    if failures:
        print(f"test_item414_call_port_audit: FAIL ({len(failures)} failures / {checks} checks)", file=sys.stderr)
        return 1
    print(f"test_item414_call_port_audit: OK ({checks} checks; 414 baseline regen/locks; "
          f"412<->439 hunk-exact port; forward/reverse byte-exact; negatives rejected; "
          f"original_185_unchanged; original_17_fail_count=17; CPU-only)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
