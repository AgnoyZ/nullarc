#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 319 offline runner: original-C AIR compute buffer read/add/write subset.

Always (hermetic, no Mesa): builds tests/test_item319_air_buffer_ops.c under
ASan/UBSan together with the original decoder and runs hand-authored bitcode
fixtures through:

  bytes -> nvmtl_air_decode_semantic_ex(BUFFER_OPS) -> nvmtl_air_decode_to_text
        -> decoded semantic assertions, independent tiny evaluator, negative
           metadata/instruction/flag cases.

When MESA_DIR/MESA_BUILD point at an external built Mesa tree (or MESA_BUILD
is unset and MESA_DIR/build plus MESA_DIR/build-dbg exist): also builds the
real libnullarc_air_nir.dylib with tools/stage3_air_nir_poc/build_dylib.sh for
the release and/or debug build, links this harness to the dylib, compiles both
the decoder text and independent golden text through the actual AIR front end
-> NIR validation -> ACO Wave32 path, compares ISA/ABI parity, asserts distinct
observable ISA outputs and compares release/debug evidence lines.

Strictly CPU-only; no GPU, IOKit device, live path, LLVM code/tool/import,
Vulkan/RADV dependency, install or system mutation. Run under nice -n 15.
"""
from __future__ import annotations

import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
TEST_C = ROOT / "tests" / "test_item319_air_buffer_ops.c"
DECODER_C = ROOT / "src" / "nmplugin" / "nvmtl_air_decode.c"
DECODER_H = ROOT / "src" / "nmplugin" / "nvmtl_air_decode.h"
BUILD_DYLIB = ROOT / "tools" / "stage3_air_nir_poc" / "build_dylib.sh"
DOC = ROOT / "docs" / "item319-air-buffer-ops.md"

DECODER_SOURCE_PATHS = frozenset({
    "src/nmplugin/nvmtl_air_decode.c",
    "src/nmplugin/nvmtl_air_decode.h",
})
GATEWAY_SOURCE_PATHS = frozenset({
    "src/nmplugin/nvmtl_air_gateway.c",
    "src/nmplugin/nvmtl_air_gateway.h",
})
STRICT_LOADER_SOURCE_PATHS = frozenset({
    "src/nmplugin/nvmtl_air_loader_strict.c",
    "src/nmplugin/nvmtl_air_loader_strict.h",
    "src/nmplugin/nvmtl_air_strict_compile.c",
    "src/nmplugin/nvmtl_air_strict_compile.h",
})

# Scoped Item 318 consumer allowlist: the standalone gateway v2 may use the
# existing default + FLOAT_VECTOR decoder interfaces only; the strict loader/
# compile adapter routes through the gateway and never calls the decoder.
# Item 319 opt-in interfaces (BUFFER_OPS/instruction structs) stay excluded.
GATEWAY_ALLOWED_DECODER_INTERFACES = frozenset({
    "NVMTL_AIR_DECODE_CONTRACT_VERSION",
    "NVMTL_AIR_DECODE_MAX_INPUT_BYTES",
    "NVMTL_AIR_DECODE_OK",
    "NVMTL_AIR_DECODE_RAW_MAGIC",
    "NVMTL_AIR_DECODE_WRAPPER_MAGIC",
    "NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR",
    "NVMTL_AIR_SEM_CONST_FLOAT",
    "NVMTL_AIR_SEM_CONST_INTEGER",
    "NVMTL_AIR_SEM_CONST_NULL",
    "NVMTL_AIR_SEM_CONST_VECTOR",
    "NVMTL_AIR_SEM_LINK_EXTERNAL",
    "NVMTL_AIR_SEM_LINK_INTERNAL",
    "NVMTL_AIR_SEM_MAX_DATALAYOUT",
    "NVMTL_AIR_SEM_MAX_FUNCTIONS",
    "NVMTL_AIR_SEM_MAX_METADATA",
    "NVMTL_AIR_SEM_MAX_NAME",
    "NVMTL_AIR_SEM_MAX_PARAMS",
    "NVMTL_AIR_SEM_MAX_TEXT",
    "NVMTL_AIR_SEM_MAX_TRIPLE",
    "NVMTL_AIR_SEM_MD_NODE",
    "NVMTL_AIR_SEM_MD_STRING",
    "NVMTL_AIR_SEM_MD_VALUE",
    "NVMTL_AIR_SEM_NO_INDEX",
    "NVMTL_AIR_SEM_STAGE_FRAGMENT",
    "NVMTL_AIR_SEM_STAGE_KERNEL",
    "NVMTL_AIR_SEM_STAGE_VERTEX",
    "NVMTL_AIR_SEM_TYPE_FLOAT",
    "NVMTL_AIR_SEM_TYPE_FUNCTION",
    "NVMTL_AIR_SEM_TYPE_INTEGER",
    "NVMTL_AIR_SEM_TYPE_POINTER",
    "NVMTL_AIR_SEM_TYPE_VECTOR",
    "NVMTL_AIR_SEM_TYPE_VOID",
    "NVMTL_AIR_SEM_VALUE_CONSTANT",
    "NVMTL_AIR_SEM_VALUE_FUNCTION",
    "nvmtl_air_decode",
    "nvmtl_air_decode_error_t",
    "nvmtl_air_decode_info_t",
    "nvmtl_air_decode_semantic",
    "nvmtl_air_decode_semantic_ex",
    "nvmtl_air_decode_status_t",
    "nvmtl_air_decode_to_text",
    "nvmtl_air_sem_const_t",
    "nvmtl_air_sem_function_t",
    "nvmtl_air_sem_md_t",
    "nvmtl_air_sem_module_t",
    "nvmtl_air_sem_type_t",
    "nvmtl_air_sem_value_t",
})

DECODER_INTERFACE_RE = re.compile(
    r"\b(?:nvmtl_air_decode[A-Za-z0-9_]*|nvmtl_air_sem[A-Za-z0-9_]*|"
    r"NVMTL_AIR_DECODE[A-Za-z0-9_]*|NVMTL_AIR_SEM[A-Za-z0-9_]*)\b"
)

FORBIDDEN_CALL_RES = (
    ("dlopen call", r"\bdlopen\s*\("),
    ("dlsym call", r"\bdlsym\s*\("),
    ("posix_spawn call", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
    ("popen/system call", r"\b(?:popen|system)\s*\("),
    ("getenv call", r"\bgetenv\s*\("),
    ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
    ("vk call", r"\bvk[A-Z][A-Za-z0-9_]*\s*\("),
)
FORBIDDEN_DECODER_NEEDLES = (
    "libLLVM", "air-opt", "libvulkan", "libnvmtl_translate", "nvmtl_cache_",
)

FORBIDDEN_DYLIB_DEPS = (
    "libLLVM", "libvulkan", "libnvmtl_translate", "vulkan", "Vulkan",
    "radeon", "Radeon", "turnip", "Turnip", "Metal", "IOKit", "LLVM",
)
FORBIDDEN_IMPORT_RE = re.compile(
    r"^(?:_?)(?:dlopen|dlsym|posix_spawn[A-Za-z0-9_]*|popen|system|execve|execl|execv|fork|"
    r"vfork|LLVM[A-Za-z0-9_]*|vk[A-Z][A-Za-z0-9_]*|xlate_[A-Za-z0-9_]*)$"
)
EXPECTED_DYLIB_EXPORTS = {
    "_nullarc_air_nir_abi_version",
    "_nullarc_air_nir_compile",
    "_nullarc_air_nir_result_free",
    "_nullarc_air_nir_graphics_abi_version",
    "_nullarc_air_nir_compile_graphics",
    "_nullarc_air_nir_free_graphics_result",
}

EXPECTED_FIXTURES = (
    "item319_add_one",
    "item319_add_seven",
    "item319_add_two_buffers",
    "item319_add_flagged",
    "item319_add_at0",
)


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def run(cmd, *, env=None, timeout=900):
    return subprocess.run(
        [str(c) for c in cmd],
        cwd=str(ROOT),
        env=env,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        timeout=timeout,
    )


def fail(msg: str) -> None:
    print(f"test_item319_air_buffer_ops: FAIL: {msg}", file=sys.stderr)


def scan_production_sources(root: pathlib.Path) -> list[str]:
    failures: list[str] = []
    plugin_dir = root / "src" / "nmplugin"
    if not plugin_dir.is_dir():
        return ["missing src/nmplugin directory"]
    for p in sorted(plugin_dir.iterdir()):
        if not p.is_file() or p.suffix not in (".c", ".h", ".m", ".mm"):
            continue
        rel = p.relative_to(root).as_posix()
        if rel in DECODER_SOURCE_PATHS:
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        if rel in GATEWAY_SOURCE_PATHS:
            for token in sorted(set(DECODER_INTERFACE_RE.findall(text))):
                if token not in GATEWAY_ALLOWED_DECODER_INTERFACES:
                    failures.append(
                        f"gateway file {rel} references unsupported decoder interface: {token}"
                    )
            continue
        if rel in STRICT_LOADER_SOURCE_PATHS:
            for token in sorted(set(DECODER_INTERFACE_RE.findall(text))):
                failures.append(
                    f"strict loader/compile file {rel} must not call the decoder directly: {token}"
                )
            for token in ("NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
                          "NVMTL_AIR_SEM_INST_GEP", "NVMTL_AIR_SEM_INST_STORE",
                          "NVMTL_AIR_SEM_ARG_KIND_BUFFER"):
                if token in text:
                    failures.append(
                        f"Item 319 opt-in interface must stay unused in production file {p.name}: {token}"
                    )
            continue
        if rel == "src/nmplugin/NVMTLLibraryLoad.m":
            if "nvmtl_air_decode" in text:
                failures.append("decoder must stay unwired; production file references it: NVMTLLibraryLoad.m")
            if "nvmtl_air_gateway" in text or "nullarc_air_gateway" in text:
                failures.append("NVMTLLibraryLoad.m must call the strict loader wrapper, not the gateway directly")
            for token in ("NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
                          "NVMTL_AIR_SEM_INST_GEP", "NVMTL_AIR_SEM_INST_STORE",
                          "NVMTL_AIR_SEM_ARG_KIND_BUFFER"):
                if token in text:
                    failures.append(
                        f"Item 319 opt-in interface must stay unused in production file {p.name}: {token}"
                    )
            continue
        if "nvmtl_air_decode" in text:
            failures.append(f"decoder must stay unwired; production file references it: {p.name}")
        if ("nvmtl_air_gateway" in text or "nullarc_air_gateway" in text or
                "NVMTL_AIR_GATEWAY" in text):
            failures.append(f"gateway must stay scoped to the strict loader/compile; production file references it: {p.name}")
        for token in ("NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
                      "NVMTL_AIR_SEM_INST_GEP", "NVMTL_AIR_SEM_INST_STORE",
                      "NVMTL_AIR_SEM_ARG_KIND_BUFFER"):
            if token in text:
                failures.append(
                    f"Item 319 opt-in interface must stay unused in production file {p.name}: {token}"
                )
    return failures


def audit(failures: list[str]) -> None:
    dec_h = read("src/nmplugin/nvmtl_air_decode.h")
    dec_c = read("src/nmplugin/nvmtl_air_decode.c")
    test_c = read("tests/test_item319_air_buffer_ops.c")
    library_load = read("src/nmplugin/NVMTLLibraryLoad.m")
    cache_ver = read("src/nmplugin/nvmtl_cache_version.h")
    cache_rec = read("src/nmplugin/nvmtl_cache_rec.h")

    for tok in (
        "NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
        "NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR",
        "NVMTL_AIR_SEMANTIC_FLAGS_KNOWN",
        "NVMTL_AIR_SEM_MAX_INSTRS",
        "NVMTL_AIR_SEM_VALUE_INSTRUCTION",
        "NVMTL_AIR_SEM_INST_GEP",
        "NVMTL_AIR_SEM_INST_CAST",
        "NVMTL_AIR_SEM_INST_LOAD",
        "NVMTL_AIR_SEM_INST_ADD",
        "NVMTL_AIR_SEM_INST_STORE",
        "NVMTL_AIR_SEM_INST_FLAG_INBOUNDS",
        "NVMTL_AIR_SEM_INST_FLAG_NUW",
        "NVMTL_AIR_SEM_INST_FLAG_NSW",
        "NVMTL_AIR_SEM_INST_FLAG_VOLATILE",
        "NVMTL_AIR_SEM_ARG_KIND_BUFFER",
        "NVMTL_AIR_SEM_ARG_KIND_THREAD_POS_GRID",
        "NVMTL_AIR_SEM_ACCESS_READ_WRITE",
        "nvmtl_air_sem_inst_t",
        "nvmtl_air_sem_arg_t",
        "Supported AIR semantic records: none yet",
    ):
        if tok not in dec_h:
            failures.append(f"decoder header missing token: {tok!r}")

    for tok in (
        "NV_FUNC_CODE_INST_BINOP",
        "NV_FUNC_CODE_INST_CAST",
        "NV_FUNC_CODE_INST_LOAD",
        "NV_FUNC_CODE_INST_GEP",
        "NV_FUNC_CODE_INST_STORE",
        "NV_GEP_WIRE_FLAGS_INBOUNDS",
        "NV_GEP_WIRE_FLAGS_INBOUNDS_NUW",
        "nv_sem_inst_gep",
        "nv_sem_inst_binop",
        "nv_sem_inst_cast",
        "nv_sem_inst_load",
        "nv_sem_inst_store",
        "nv_sem_validate_buffer_meta",
        "nv_sem_validate_arg_desc",
        "nv_tb_inst_line",
        "nv_tb_value_untyped",
        "NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
    ):
        if tok not in dec_c:
            failures.append(f"decoder source missing token: {tok!r}")

    for bad, pat in FORBIDDEN_CALL_RES:
        if re.search(pat, dec_c):
            failures.append(f"decoder must not contain {bad}")
    for needle in FORBIDDEN_DECODER_NEEDLES:
        if needle in dec_c:
            failures.append(f"decoder must not reference {needle!r}")

    failures.extend(scan_production_sources(ROOT))

    for anchor in ("air-runtime/libLLVM.dylib", "LLVMParseBitcodeInContext2", "NVMTL_AIR_OPT"):
        if anchor not in library_load:
            failures.append(f"legacy cold-decode anchor missing: {anchor!r}")
    if '#define NVMTL_CACHE_CONTRACT_VERSION "a1"' not in cache_ver:
        failures.append("NVMTL_CACHE_CONTRACT_VERSION must remain a1")
    if "NVMTL_CACHE_KIND_AIR_TEXT = 3" not in cache_rec:
        failures.append("NVMTL_CACHE_KIND_AIR_TEXT must remain 3")

    for tok in (
        "item319_add_one", "item319_add_seven", "item319_add_two_buffers",
        "item319_add_flagged", "item319_add_at0",
        "kGoldenAddOne", "kGoldenAddSeven", "kGoldenTwoBuffers",
        "kGoldenFlagged", "kGoldenAt0",
        "NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS",
        "NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR",
        "NVMTL_AIR_SEM_INST_FLAG_INBOUNDS",
        "NVMTL_AIR_SEM_INST_FLAG_NUW",
        "NVMTL_AIR_SEM_INST_FLAG_NSW",
        "NVMTL_AIR_SEM_INST_FLAG_VOLATILE",
        "eval_kernel",
        "frontend_case",
        "store to read-only buffer",
        "load from write-only buffer",
        "unreachable metadata record",
        "instruction count limit",
        "bit 1 flag remains unknown",
    ):
        if tok not in test_c:
            failures.append(f"test harness missing token: {tok!r}")

    # Privacy: no absolute user/volume paths in the new files.
    private_prefixes = ("/" + "Users" + "/", "/" + "Volumes" + "/")
    for rel in (
        "src/nmplugin/nvmtl_air_decode.h", "src/nmplugin/nvmtl_air_decode.c",
        "tests/test_item319_air_buffer_ops.c", "tests/test_item319_air_buffer_ops.py",
        "docs/item319-air-buffer-ops.md",
    ):
        path = ROOT / rel
        if not path.is_file():
            failures.append(f"missing required Item 319 file: {rel}")
            continue
        txt = path.read_text(encoding="utf-8")
        if any(pref in txt for pref in private_prefixes):
            failures.append(f"private absolute path in {rel}")

    if not DOC.is_file():
        failures.append("missing docs/item319-air-buffer-ops.md")
    else:
        doc = DOC.read_text(encoding="utf-8").lower()
        for tok in (
            "item 319", "hand-authored", "apple", "xcrun", "metal",
            "unavailable", "mesa_dir", "release", "debug", "asan", "ubsan",
            "unwired", "a1", "fixed record", "relative", "buffer", "add",
            "store", "gep", "alignment", "address space", "flags",
            "negative",
        ):
            if tok not in doc:
                failures.append(f"doc missing token: {tok!r}")


def audit_dylib(dylib: pathlib.Path, failures: list[str]) -> None:
    proc = run(["otool", "-L", str(dylib)])
    if proc.returncode != 0:
        failures.append("otool -L failed on frontend dylib")
        return
    for line in proc.stdout.splitlines()[1:]:
        dep = line.strip().split(" (", 1)[0]
        if not dep or dep.startswith("@rpath/libnullarc_air_nir.dylib"):
            continue
        for needle in FORBIDDEN_DYLIB_DEPS:
            if needle in dep:
                failures.append(f"forbidden dylib dependency {dep!r} contains {needle!r}")
        if not (dep.startswith("/usr/lib/") or dep.startswith("/System/Library/")):
            failures.append(f"unexpected non-system dylib dependency: {dep!r}")
    proc = run(["nm", "-gU", str(dylib)])
    if proc.returncode != 0:
        failures.append("nm -gU failed on frontend dylib")
        return
    visible = set()
    for line in proc.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[-2] == "T":
            visible.add(parts[-1])
    if visible != EXPECTED_DYLIB_EXPORTS:
        failures.append(f"dylib exports mismatch: got={sorted(visible)}")
    proc = run(["nm", "-u", str(dylib)])
    if proc.returncode != 0:
        failures.append("nm -u failed on frontend dylib")
        return
    for line in proc.stdout.splitlines():
        sym = line.strip().split(" (", 1)[0]
        if not sym or sym in ("_mh_execute_header", "_popen", "_system"):
            # _popen/_system are pre-existing imports of the external Mesa
            # util build linked into libnullarc_air_nir.dylib; the original
            # decoder source itself is separately audited to contain no such
            # call and the standalone gateway/dlopen-free link path is covered
            # by the Item 317 dependency/link regressions.
            continue
        if FORBIDDEN_IMPORT_RE.match(sym):
            failures.append(f"forbidden undefined/imported symbol in dylib: {sym}")


def build_and_run_hermetic(tmp: pathlib.Path, failures: list[str]) -> str:
    binary = tmp / "test_item319_air_buffer_ops"
    cc = os.environ.get("CC", "cc")
    proc = run([
        cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-Isrc/nmplugin", str(TEST_C), str(DECODER_C), "-o", str(binary),
    ])
    if proc.returncode != 0:
        failures.append("C harness hermetic build failed:\n" + proc.stdout)
        return ""
    env = dict(os.environ)
    env["ASAN_OPTIONS"] = "detect_leaks=0"
    proc = run([str(binary)], env=env)
    if proc.returncode != 0 or "failures=0" not in proc.stdout:
        failures.append("hermetic C harness run failed:\n" + proc.stdout)
        return proc.stdout
    return proc.stdout.strip()


def audit_decoder_object(tmp: pathlib.Path, failures: list[str]) -> None:
    obj = tmp / "nvmtl_air_decode.o"
    cc = os.environ.get("CC", "cc")
    proc = run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                "-Isrc/nmplugin", "-c", str(DECODER_C), "-o", str(obj)])
    if proc.returncode != 0:
        failures.append("decoder object build failed:\n" + proc.stdout)
        return
    nm = shutil.which("nm") or "/usr/bin/nm"
    proc = run([nm, "-g", str(obj)])
    if proc.returncode != 0:
        failures.append("decoder object nm audit failed")
        return
    if "_nvmtl_air_decode_semantic_ex" not in proc.stdout:
        failures.append("decoder object missing semantic_ex symbol")
    if "_nvmtl_air_decode_to_text" not in proc.stdout:
        failures.append("decoder object missing to_text symbol")
    for sym in re.findall(r"(?m)^[0-9A-Fa-f]+\s+[TDSB]\s+(\S+)\s*$", proc.stdout):
        if not sym.startswith("_nvmtl_air_decode_"):
            failures.append(f"unexpected decoder global symbol: {sym}")


def mesa_variants() -> list[tuple[str, pathlib.Path]]:
    mesa_dir = os.environ.get("MESA_DIR", "").strip()
    mesa_build = os.environ.get("MESA_BUILD", "").strip()
    if not mesa_dir:
        return []
    base = pathlib.Path(mesa_dir)
    if mesa_build:
        return [("custom", pathlib.Path(mesa_build))]
    variants = []
    rel = base / "build"
    dbg = base / "build-dbg"
    if rel.is_dir():
        variants.append(("release", rel))
    if dbg.is_dir():
        variants.append(("debug", dbg))
    if not variants:
        return [("release", rel)]
    return variants


def run_frontend_variant(label: str, mesa_build: pathlib.Path,
                         tmp: pathlib.Path, failures: list[str]) -> list[str]:
    vdir = tmp / f"frontend-{label}"
    vdir.mkdir(parents=True, exist_ok=True)
    dylib = vdir / "libnullarc_air_nir.dylib"
    genv = dict(os.environ)
    genv["MESA_DIR"] = os.environ.get("MESA_DIR", "").strip()
    genv["MESA_BUILD"] = str(mesa_build)
    genv["TMPDIR"] = str(tmp)
    proc = run(["sh", str(BUILD_DYLIB), str(dylib)], env=genv)
    if proc.returncode != 0 or not dylib.is_file():
        failures.append(f"could not build {label} libnullarc_air_nir.dylib:\n" + proc.stdout)
        return []
    audit_dylib(dylib, failures)

    binary = vdir / "test_item319_air_buffer_ops_fe"
    cc = os.environ.get("CC", "cc")
    proc = run([
        cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-DITEM319_HAVE_FRONTEND=1", "-Isrc/nmplugin",
        str(TEST_C), str(DECODER_C),
        "-L" + str(vdir), "-lnullarc_air_nir", "-Wl,-rpath," + str(vdir),
        "-o", str(binary),
    ])
    if proc.returncode != 0:
        failures.append(f"{label} frontend harness build failed:\n" + proc.stdout)
        return []
    env = dict(os.environ)
    env["ASAN_OPTIONS"] = "detect_leaks=0"
    proc = run([str(binary)], env=env)
    if proc.returncode != 0 or "failures=0" not in proc.stdout:
        failures.append(f"{label} frontend harness run failed:\n" + proc.stdout)
        return []
    evidence = [ln for ln in proc.stdout.splitlines() if ln.startswith("EVIDENCE ")]
    labels = [ln.split()[1] for ln in evidence]
    if tuple(labels) != EXPECTED_FIXTURES:
        failures.append(f"{label} evidence fixtures mismatch: got={labels}")
    print(proc.stdout.strip())
    return evidence


def main() -> int:
    failures: list[str] = []
    audit(failures)
    if failures:
        for msg in failures:
            print(f"FAIL: {msg}", file=sys.stderr)
        print(f"test_item319_air_buffer_ops: {len(failures)} audit violation(s)",
              file=sys.stderr)
        return 1

    build_root = ROOT / "build"
    build_root.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item319-air-buffer-ops-",
                                        dir=str(build_root)))
    try:
        audit_decoder_object(tmp, failures)
        hermetic = build_and_run_hermetic(tmp, failures)
        if failures:
            for msg in failures:
                print(f"FAIL: {msg}", file=sys.stderr)
            print(f"test_item319_air_buffer_ops: {len(failures)} failure(s)",
                  file=sys.stderr)
            return 1
        print(hermetic)

        variants = mesa_variants()
        if not variants:
            print("test_item319_air_buffer_ops: OK (hermetic decode/text/evaluator/"
                  "negative checks; real AIR frontend parity skipped: set MESA_DIR "
                  "and MESA_BUILD to an external Mesa build tree; Metal compiler "
                  "unavailable so fixtures are hand-authored bitcode)")
            return 0

        evidence_by_label: dict[str, list[str]] = {}
        for label, mesa_build in variants:
            evidence = run_frontend_variant(label, mesa_build, tmp, failures)
            evidence_by_label[label] = evidence

        if len(variants) > 1:
            base = evidence_by_label.get(variants[0][0], [])
            for label, _ in variants[1:]:
                other = evidence_by_label.get(label, [])
                if base != other:
                    failures.append(
                        f"release/debug evidence mismatch: {variants[0][0]} vs {label}"
                    )
            if not failures:
                print("test_item319_air_buffer_ops: release/debug evidence identical "
                      f"({len(base)} fixtures)")

        if failures:
            for msg in failures:
                print(f"FAIL: {msg}", file=sys.stderr)
            print(f"test_item319_air_buffer_ops: {len(failures)} failure(s)",
                  file=sys.stderr)
            return 1
        print("test_item319_air_buffer_ops: OK (hermetic decode/text/evaluator/"
              "negative checks + actual AIR frontend through libnullarc_air_nir.dylib: "
              "uint buffer read/add/write NIR/ACO ISA/ABI parity, hand-authored "
              "bitcode; strictly CPU-only)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
