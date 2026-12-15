#!/usr/bin/env python3
"""Offline checks for the Item 76 translator pipeline, B-29 and B-36.

Verifies the pinned-source build script and patch series without a network or a
build, and, when a candidate libnvmtl_translate.dylib is available, translates
three synthetic AIR modules on the CPU and validates the SPIR-V:

  * B-29 load-only merge: an addrspace(0) pointer phi joining a Function alloca
    and a Private global now lowers to per-edge loads plus a value phi; the
    result must be valid SPIR-V with no pointer phi.
  * B-29 store-through merge: the same merge stored through must stay refused,
    because no Vulkan pointer storage class can name both objects.
  * B-36 vertex amplification: with count 2 the vertex stage must declare
    OpCapability MultiView and BuiltIn ViewIndex and bind the count 2; with
    count 1 it must keep the single-view constants 0 and 1.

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
    if count is not None:
        setter = lib.nvmtl_translate_set_vertex_amplification_count
        setter.argtypes = [c.c_uint32]
        setter(count)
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
    check("three synthetic fixtures are committed", len(fixtures) == 3, ", ".join(p.name for p in fixtures))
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


def translation_checks(libpath):
    has_dis = shutil.which("spirv-dis") is not None
    has_val = shutil.which("spirv-val") is not None

    rc, blob, err = translate(libpath, FIXTURES / "b29_pointer_merge_loads.ll", "kernel")
    check("B-29 load-only merge translates", rc == 0 and len(blob) > 0, err)
    if rc == 0:
        check("B-29 result is valid SPIR-V", validate(blob, "b29") is True)
        asm = disassemble(blob, "b29")
        if asm is not None:
            check("B-29 emits no pointer phi", "OpPhi %_ptr_" not in asm)
            check("B-29 emits a value phi over the two loads",
                  re.search(r"OpPhi %uint %\d+ %\d+ %\d+ %\d+", asm) is not None)
        print(f"     b29 sha256={hashlib.sha256(blob).hexdigest()} bytes={len(blob)}")

    rc, _, err = translate(libpath, FIXTURES / "b29_pointer_merge_stores.ll", "kernel")
    check("B-29 store-through merge stays refused", rc != 0 and "pointer merge storage mismatch" in err, err)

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