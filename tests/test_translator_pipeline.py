#!/usr/bin/env python3
"""Offline checks for the Item 76 / Wave 7B translator pipeline, B-29 and B-36.

Verifies the pinned-source build script and patch series without a network or a
build, and, when a candidate libnvmtl_translate.dylib is available, translates
the synthetic AIR modules on the CPU and validates the SPIR-V:

  * B-29 load-only merge: an addrspace(0) pointer phi joining a Function alloca
    and a Private global lowers to per-edge loads plus a value phi; the result
    must be valid SPIR-V with no pointer phi.
  * B-29 store-through merges (Function/Private phi, two Function allocas,
    sliding-window loop backedge, and cross-storage pointer select): the merge
    lowers via an integer arm-tag phi with tag-guarded stores and tag-selected
    loads, producing valid SPIR-V with no pointer phi.
  * B-29 escaping-use negative control: a mixed pointer phi converted via
    ptrtoint must stay refused with the storage-mismatch diagnostic.
  * B-36 vertex amplification: with count 2/4 the vertex stage must declare
    OpCapability MultiView and BuiltIn ViewIndex and bind the requested count;
    with count 0/1 or an out-of-range count it must keep constants 0 and 1 and
    declare neither MultiView nor ViewIndex. Fragment amplification must also
    declare Flat on ViewIndex. The sampler JSON path must honor
    "vertex_amplification".

No Metal or Vulkan device, no plugin load, no GPU work.
"""
import ctypes as c
import hashlib
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools/translator/build-translator.sh"
PATCH_DIR = ROOT / "tools/translator/patches"
FIXTURES = ROOT / "tests/fixtures/translator"
README = ROOT / "tools/translator/README.md"
DOC = ROOT / "docs/TRANSLATOR-PIPELINE-B29-B36.md"
ITEM35 = ROOT / "tools/item35-air-imageblock/0001-imageblock-per-lane-coordinate-scale.patch"
PINNED_SHA256 = "1252d982578b19e18144266aab994bb354a757c7491dcb33c15518b6791c3f3c"
DEFAULT_SRC = Path(os.environ.get("ITEM76_TRANSLATOR_SRC", "/tmp/item76-translator-src"))

CHECKS = []


def check(name, condition, detail=""):
    CHECKS.append(bool(condition))
    print(("ok   " if condition else "FAIL ") + name + ((" - " + detail) if detail and not condition else ""))


def load_dylib():
    candidates = [
        os.environ.get("ITEM76_TRANSLATOR_DYLIB"),
        str(ROOT / "build/translator/libnvmtl_translate.dylib"),
    ]
    for candidate in candidates:
        if candidate and Path(candidate).is_file():
            return Path(candidate)
    return None


def translate(libpath, module, stage, count=None):
    lib = c.CDLL(str(libpath))
    u8p = c.POINTER(c.c_uint8)
    lib.nvmtl_translate_set_caps.argtypes = [c.c_uint32]
    lib.nvmtl_translate_set_caps(3)
    lib.nvmtl_translate_free.argtypes = [u8p, c.c_size_t]
    lib.nvmtl_translate.argtypes = [
        c.c_char_p, c.c_char_p, c.POINTER(u8p), c.POINTER(c.c_size_t), c.c_char_p, c.c_size_t,
    ]
    setter = lib.nvmtl_translate_set_vertex_amplification_count
    setter.argtypes = [c.c_uint32]
    setter(0 if count is None else count)
    out = u8p()
    size = c.c_size_t()
    err = c.create_string_buffer(8192)
    rc = lib.nvmtl_translate(
        Path(module).read_bytes(), stage.encode(), c.byref(out), c.byref(size), err, len(err)
    )
    if rc != 0:
        return rc, b"", err.value.decode(errors="replace")
    data = c.string_at(out, size.value)
    lib.nvmtl_translate_free(out, size.value)
    return 0, data, ""


def translate_samplers(libpath, module, stage, json_text, count=0):
    lib = c.CDLL(str(libpath))
    u8p = c.POINTER(c.c_uint8)
    lib.nvmtl_translate_set_caps.argtypes = [c.c_uint32]
    lib.nvmtl_translate_set_caps(3)
    lib.nvmtl_translate_free.argtypes = [u8p, c.c_size_t]
    lib.nvmtl_translate_samplers.argtypes = [
        c.c_char_p, c.c_char_p, c.c_char_p, c.POINTER(u8p), c.POINTER(c.c_size_t),
        c.c_char_p, c.c_size_t,
    ]
    setter = lib.nvmtl_translate_set_vertex_amplification_count
    setter.argtypes = [c.c_uint32]
    setter(count)
    out = u8p()
    size = c.c_size_t()
    err = c.create_string_buffer(8192)
    rc = lib.nvmtl_translate_samplers(
        Path(module).read_bytes(), stage.encode(), json_text.encode(),
        c.byref(out), c.byref(size), err, len(err),
    )
    if rc != 0:
        return rc, b"", err.value.decode(errors="replace")
    data = c.string_at(out, size.value)
    lib.nvmtl_translate_free(out, size.value)
    return 0, data, ""


def disassemble(blob, tag):
    spirv_dis = shutil.which("spirv-dis")
    if not spirv_dis:
        return None
    tmp = Path(os.environ.get("TMPDIR", "/tmp")) / f"item76-{tag}.spv"
    tmp.write_bytes(blob)
    try:
        proc = subprocess.run([spirv_dis, str(tmp)], capture_output=True, text=True)
    finally:
        tmp.unlink(missing_ok=True)
    return proc.stdout if proc.returncode == 0 else None


def validate(blob, tag):
    spirv_val = shutil.which("spirv-val")
    if not spirv_val:
        return None
    tmp = Path(os.environ.get("TMPDIR", "/tmp")) / f"item76-{tag}.spv"
    tmp.write_bytes(blob)
    try:
        proc = subprocess.run([spirv_val, str(tmp)], capture_output=True, text=True)
    finally:
        tmp.unlink(missing_ok=True)
    return proc.returncode == 0


def repository_checks():
    check("build script is present and executable", SCRIPT.is_file() and os.access(SCRIPT, os.X_OK))
    patches = sorted(PATCH_DIR.glob("*.patch"))
    names = [p.name for p in patches]
    check("patch series carries B-29", any("b29" in n for n in names), ", ".join(names))
    check("patch series carries B-36", any("b36" in n for n in names), ", ".join(names))
    check("every patch declares LGPL-3.0-or-later",
          all("SPDX-License-Identifier: LGPL-3.0-or-later" in p.read_text() for p in patches))
    check("every patch carries an upstream derivation note",
          all("NullMoth macOS driver 2.4.1" in p.read_text() for p in patches))
    check("README and audit document exist", README.is_file() and DOC.is_file())
    readme = README.read_text() if README.is_file() else ""
    check("README pins the source tarball SHA-256", PINNED_SHA256 in readme)
    check("README names the LGPL-3.0-or-later obligation", "LGPL-3.0-or-later" in readme)
    fixtures = sorted(FIXTURES.glob("*.ll"))
    expected_fixtures = {
        "b29_pointer_merge_loads.ll",
        "b29_pointer_merge_stores.ll",
        "b29_pointer_merge_two_allocas_stores.ll",
        "b29_pointer_merge_loop.ll",
        "b29_pointer_select_stores.ll",
        "b29_pointer_merge_escape.ll",
        "b36_vertex_amplification.ll",
        "b36_fragment_amplification.ll",
    }
    check("all synthetic translator fixtures are committed",
          {f.name for f in fixtures} == expected_fixtures,
          ", ".join(p.name for p in fixtures))
    check("fixtures are MIT and synthetically named",
          all("SPDX-License-Identifier: MIT" in f.read_text() and "Synthetic" in f.read_text()
              for f in fixtures))
    committed = list(PATCH_DIR.glob("*.patch")) + fixtures + [SCRIPT]
    leaks = [str(p.relative_to(ROOT)) for p in committed if "/Users/" in p.read_text()]
    check("committed translator files hold no personal host path", not leaks, ", ".join(leaks))
    trailers = [str(p.relative_to(ROOT)) for p in committed
                if re.search(r"Co-Authored-By: Claude|Generated with .*Claude", p.read_text())]
    check("committed translator files hold no AI authorship trailer", not trailers, ", ".join(trailers))


def dry_run_check():
    env = dict(os.environ)
    env["ITEM76_TRANSLATOR_SRC"] = str(Path(os.environ.get("TMPDIR", "/tmp")) / "item76-missing-source")
    proc = subprocess.run(["sh", str(SCRIPT), "--dry-run"], capture_output=True, text=True, env=env)
    out = proc.stdout
    check("build script dry run exits 0", proc.returncode == 0, proc.stderr.strip())
    check("dry run reports PASS", "PASS dry run" in out)
    check("dry run pins the tarball SHA-256", PINNED_SHA256 in out)
    check("dry run lists the B-29 and B-36 patches",
          "0002-b29" in out and "0003-b36" in out)
    check("dry run expects the 19-symbol ABI including the amplification setter",
          "expected exported symbols: 19" in out)
    check("dry run does not require cargo or a network", "source: missing" in out)


def patch_check():
    source = DEFAULT_SRC / "nvmtl-translator-2.4.1"
    if not (source / "translator/translator").is_dir() and not (DEFAULT_SRC / "translator/translator").is_dir():
        print("skip patch application: no extracted translator source under " + str(DEFAULT_SRC))
        return
    env = dict(os.environ)
    env["ITEM76_TRANSLATOR_SRC"] = str(DEFAULT_SRC)
    proc = subprocess.run(["sh", str(SCRIPT), "--check"], capture_output=True, text=True, env=env)
    out = proc.stdout + proc.stderr
    check("every patch applies to the pinned source", proc.returncode == 0, out.strip())
    check("patch check reports the Item 35 compatibility patch",
          "0001-imageblock-per-lane-coordinate-scale.patch" in out)


def _check_mixed_phi_lowering(libpath, fixture, tag, extra_contains=(), expect_tag_phi=True):
    rc, blob, err = translate(libpath, FIXTURES / fixture, "kernel")
    check(f"{tag} translates", rc == 0 and len(blob) > 0, err)
    if rc == 0:
        check(f"{tag} SPIR-V is valid", validate(blob, tag) is True)
        asm = disassemble(blob, tag)
        if asm is not None:
            check(f"{tag} emits no pointer phi", "OpPhi %_ptr_" not in asm)
            if expect_tag_phi:
                check(f"{tag} emits an integer arm-tag phi",
                      re.search(r"OpPhi %uint %uint_\d+ %\d+ %uint_\d+ %\d+", asm) is not None)
                check(f"{tag} emits tag-guarded stores",
                      "OpIEqual %bool" in asm and "OpBranchConditional" in asm and "OpStore" in asm)
            for token in extra_contains:
                check(f"{tag} contains {token!r}", token in asm)
        print(f"     {tag} sha256={hashlib.sha256(blob).hexdigest()} bytes={len(blob)}")
    return rc == 0


def translation_checks(libpath):
    # B-29 load-only merge: exact per-edge loads + value phi.
    rc, blob, err = translate(libpath, FIXTURES / "b29_pointer_merge_loads.ll", "kernel")
    check("B-29 load-only merge translates", rc == 0 and len(blob) > 0, err)
    if rc == 0:
        check("B-29 load-only result is valid SPIR-V", validate(blob, "b29") is True)
        asm = disassemble(blob, "b29")
        if asm is not None:
            check("B-29 load-only emits no pointer phi", "OpPhi %_ptr_" not in asm)
            check("B-29 load-only emits a value phi over the two loads",
                  re.search(r"OpPhi %uint %\d+ %\d+ %\d+ %\d+", asm) is not None)
        print(f"     b29 sha256={hashlib.sha256(blob).hexdigest()} bytes={len(blob)}")

    # B-29 store-through merges (depthwiseConv_3x3 shapes): arm-tag phi lowering.
    _check_mixed_phi_lowering(libpath, "b29_pointer_merge_stores.ll", "b29-store-phi")
    _check_mixed_phi_lowering(libpath, "b29_pointer_merge_two_allocas_stores.ll", "b29-two-allocas")
    _check_mixed_phi_lowering(libpath, "b29_pointer_merge_loop.ll", "b29-loop-phi")
    _check_mixed_phi_lowering(
        libpath, "b29_pointer_select_stores.ll", "b29-select-store",
        extra_contains=("OpSelectionMerge", "OpLogicalNot", "OpSelect %float"),
        expect_tag_phi=False,
    )

    # B-29 escaping use (ptrtoint) must stay refused (no Vulkan storage class).
    rc, _, err = translate(libpath, FIXTURES / "b29_pointer_merge_escape.ll", "kernel")
    check("B-29 escaping mixed pointer stays refused",
          rc != 0 and "pointer merge storage mismatch" in err, err)

    # B-36 vertex amplification: single-view, amplified, and over-range clamp.
    rc, blob, err = translate(libpath, FIXTURES / "b36_vertex_amplification.ll", "vertex", count=0)
    check("B-36 single-view translation still succeeds", rc == 0 and len(blob) > 0, err)
    if rc == 0:
        check("B-36 single-view SPIR-V is valid", validate(blob, "b36-single") is True)
        asm = disassemble(blob, "b36-single")
        if asm is not None:
            check("B-36 single view declares no MultiView", "OpCapability MultiView" not in asm)
            check("B-36 single view declares no ViewIndex", "BuiltIn ViewIndex" not in asm)
            check("B-36 single view keeps the constants 0 and 1",
                  "OpConstant %ushort 0" in asm and "OpConstant %ushort 1" in asm)

    rc, blob, err = translate(libpath, FIXTURES / "b36_vertex_amplification.ll", "vertex", count=2)
    check("B-36 amplified translation succeeds", rc == 0 and len(blob) > 0, err)
    if rc == 0:
        check("B-36 amplified SPIR-V is valid", validate(blob, "b36-amp") is True)
        asm = disassemble(blob, "b36-amp")
        if asm is not None:
            check("B-36 amplified declares OpCapability MultiView", "OpCapability MultiView" in asm)
            check("B-36 amplified declares BuiltIn ViewIndex", "BuiltIn ViewIndex" in asm)
            check("B-36 amplified binds the count 2", "OpConstant %ushort 2" in asm)
        print(f"     b36 sha256={hashlib.sha256(blob).hexdigest()} bytes={len(blob)}")

    rc, blob, err = translate(libpath, FIXTURES / "b36_vertex_amplification.ll", "vertex", count=4)
    check("B-36 count=4 translation succeeds", rc == 0 and len(blob) > 0, err)
    if rc == 0:
        check("B-36 count=4 SPIR-V is valid", validate(blob, "b36-amp4") is True)
        asm = disassemble(blob, "b36-amp4")
        if asm is not None:
            check("B-36 count=4 binds the count 4",
                  "OpCapability MultiView" in asm and "BuiltIn ViewIndex" in asm
                  and "OpConstant %ushort 4" in asm)

    rc, blob, err = translate(libpath, FIXTURES / "b36_vertex_amplification.ll", "vertex", count=99)
    check("B-36 out-of-range count clamps to single-view", rc == 0 and len(blob) > 0, err)
    if rc == 0:
        asm = disassemble(blob, "b36-clamp")
        if asm is not None:
            check("B-36 clamped count declares no MultiView/ViewIndex",
                  "OpCapability MultiView" not in asm and "BuiltIn ViewIndex" not in asm
                  and "OpConstant %ushort 1" in asm)

    # B-36 fragment amplification: Flat-decorated ViewIndex + count constant.
    rc, blob, err = translate(libpath, FIXTURES / "b36_fragment_amplification.ll", "fragment", count=1)
    check("B-36 fragment single-view succeeds", rc == 0 and len(blob) > 0, err)
    if rc == 0:
        check("B-36 fragment single-view SPIR-V is valid", validate(blob, "b36-frag1") is True)
        asm = disassemble(blob, "b36-frag1")
        if asm is not None:
            check("B-36 fragment single-view declares no MultiView/ViewIndex",
                  "OpCapability MultiView" not in asm and "BuiltIn ViewIndex" not in asm)

    rc, blob, err = translate(libpath, FIXTURES / "b36_fragment_amplification.ll", "fragment", count=2)
    check("B-36 fragment amplified translation succeeds", rc == 0 and len(blob) > 0, err)
    if rc == 0:
        check("B-36 fragment amplified SPIR-V is valid", validate(blob, "b36-frag2") is True)
        asm = disassemble(blob, "b36-frag2")
        if asm is not None:
            check("B-36 fragment amplified declares MultiView + ViewIndex + Flat + count 2",
                  "OpCapability MultiView" in asm and "BuiltIn ViewIndex" in asm
                  and "Flat" in asm and "OpConstant %ushort 2" in asm)

    # B-36 sampler JSON path: explicit vertex_amplification overrides thread-local 0.
    rc, blob, err = translate_samplers(
        libpath, FIXTURES / "b36_vertex_amplification.ll", "vertex",
        '{"samplers":{},"constants":{},"vertex_amplification":2}', count=0,
    )
    check("B-36 sampler JSON vertex_amplification=2 succeeds", rc == 0 and len(blob) > 0, err)
    if rc == 0:
        check("B-36 sampler JSON SPIR-V is valid", validate(blob, "b36-json") is True)
        asm = disassemble(blob, "b36-json")
        if asm is not None:
            check("B-36 sampler JSON binds MultiView + ViewIndex + count 2",
                  "OpCapability MultiView" in asm and "BuiltIn ViewIndex" in asm
                  and "OpConstant %ushort 2" in asm)

    needed = ["nvmtl_translate", "nvmtl_translate_set_vertex_amplification_count"]
    exported = subprocess.run(["nm", "-gU", str(libpath)], capture_output=True, text=True).stdout
    check("candidate keeps the 18-symbol ABI and adds the amplification setter",
          all(("_" + name + "\n") in exported or exported.rstrip().endswith("_" + name) for name in needed)
          and len([line for line in exported.splitlines() if line.strip()]) == 19)


def main():
    repository_checks()
    dry_run_check()
    patch_check()
    libpath = load_dylib()
    if libpath is None:
        print("skip CPU translation: no candidate libnvmtl_translate.dylib "
              "(set ITEM76_TRANSLATOR_DYLIB or run tools/translator/build-translator.sh)")
    else:
        print("candidate: " + str(libpath) + " sha256=" +
              hashlib.sha256(libpath.read_bytes()).hexdigest())
        translation_checks(libpath)
    print(f"{sum(CHECKS)}/{len(CHECKS)} checks passed")
    return 0 if all(CHECKS) else 1


if __name__ == "__main__":
    raise SystemExit(main())