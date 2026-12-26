#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 303 2C offline contract: minimal original-C semantic AIR subset audit."""
from __future__ import annotations

import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def main() -> int:
    failures: list[str] = []

    def fail(msg: str) -> None:
        failures.append(msg)

    dec_h = read("src/nmplugin/nvmtl_air_decode.h")
    dec_c = read("src/nmplugin/nvmtl_air_decode.c")
    test_c = read("tests/test_air_decode_semantic.c")
    doc = read("docs/item303-llvm-free-air-decode.md")
    makefile = read("Makefile")
    ci = read("tools/nullarc_offline_ci.py")
    library_load = read("src/nmplugin/NVMTLLibraryLoad.m")
    cache_ver = read("src/nmplugin/nvmtl_cache_version.h")
    cache_rec = read("src/nmplugin/nvmtl_cache_rec.h")

    for tok in (
        "NVMTL_AIR_SEM_MAX_TYPES",
        "NVMTL_AIR_SEM_TYPE_FUNCTION",
        "nvmtl_air_decode_semantic(const uint8_t *air, size_t air_size,",
        "nvmtl_air_decode_to_text(const nvmtl_air_sem_module_t *mod,",
        "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC = -21",
        "NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE",
        "NVMTL_AIR_SEM_STAGE_KERNEL",
        "NVMTL_AIR_SEM_MD_NODE",
        "return_const_index",
    ):
        if tok not in dec_h:
            fail(f"semantic header missing token: {tok!r}")
    for tok in (
        "nv_sem_module_record",
        "nv_sem_type_record",
        "nv_sem_const_record",
        "nv_sem_function_record",
        "nv_sem_metadata_record",
        "nv_sem_strtab_record",
        "nv_sem_finalize",
        "nv_tb_md_operand",
        "NV_BLOCK_STRTAB",
        "NV_TYPE_CODE_OPAQUE_POINTER",
        "NV_FUNC_CODE_DECLAREBLOCKS",
        "NV_FUNC_CODE_INST_RET",
        "NV_MD_CODE_NAMED_NODE",
        "air.simdgroup_matrix_8x8",
        "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC",
    ):
        if tok not in dec_c:
            fail(f"semantic decoder missing token: {tok!r}")
    for bad, pat in (
        ("dlopen call", r"\bdlopen\s*\("),
        ("dlsym call", r"\bdlsym\s*\("),
        ("posix_spawn call", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
        ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
        ("nvmtl_vk call", r"\bnvmtl_vk_[A-Za-z0-9_]*\s*\("),
    ):
        if re.search(pat, dec_c):
            fail(f"semantic decoder must not contain {bad}")
    for needle in ("libLLVM", "air-opt", "libvulkan", "libnvmtl_translate", "nvmtl_cache_"):
        if needle in dec_c:
            fail(f"semantic decoder must not reference {needle!r}")

    # No runtime wiring / gate unwired / legacy/cache unchanged.
    for p in sorted((ROOT / "src" / "nmplugin").iterdir()):
        if p.name in ("nvmtl_air_decode.c", "nvmtl_air_decode.h",
                      "nvmtl_air_gateway.c", "nvmtl_air_gateway.h",
                      "nvmtl_air_loader_strict.c", "nvmtl_air_loader_strict.h",
                      "nvmtl_air_strict_compile.c", "nvmtl_air_strict_compile.h"):
            continue
        if p.suffix not in (".c", ".h", ".m", ".mm"):
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        if "nvmtl_air_decode_semantic" in text or "nvmtl_air_decode_to_text" in text:
            fail(f"semantic decoder must stay unwired; production file references it: {p.name}")
        if p.name != "nvmtl_g2_standalone_gate.h":
            if "NVMTL_RENDER_G2_STANDALONE" in text or "nvmtl_g2_standalone_parse_gate" in text:
                fail(f"standalone gate must remain unwired; production file references it: {p.name}")
    if "nvmtl_air_decode_semantic" in library_load:
        fail("NVMTLLibraryLoad.m must not call the semantic decoder")
    if "nvmtl_air_decode_semantic" in read("src/nmplugin/nvmtl_air_loader_strict.c"):
        fail("strict loader must not call the semantic decoder directly")
    if "nvmtl_air_decode_semantic" in read("src/nmplugin/nvmtl_air_strict_compile.c"):
        fail("strict compile adapter must not call the semantic decoder directly")
    for anchor in ("air-runtime/libLLVM.dylib", "LLVMParseBitcodeInContext2", "NVMTL_AIR_OPT"):
        if anchor not in library_load:
            fail(f"legacy cold-decode anchor missing from NVMTLLibraryLoad.m: {anchor!r}")
    if '#define NVMTL_CACHE_CONTRACT_VERSION "a1"' not in cache_ver:
        fail("NVMTL_CACHE_CONTRACT_VERSION must remain a1")
    if "NVMTL_CACHE_KIND_AIR_TEXT = 3" not in cache_rec:
        fail("NVMTL_CACHE_KIND_AIR_TEXT must remain kind 3")

    for tok in (
        "test_positive_min_module",
        "test_positive_variants",
        "test_negative_cases",
        "test_api_edges",
        "expected_base_text",
        "matrix unroll marker",
        "bad type param ref",
        "ret rel out of range",
        "metadata node bad ref",
        "strtab name offset",
        "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC",
        "NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE",
        "NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT",
        "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_VERSION",
        "bw_begin_block",
    ):
        if tok not in test_c:
            fail(f"semantic fixture test missing token: {tok!r}")

    for tok in ("semantic", "version-2", "matrix", "cache", "unwired", "text"):
        if tok.lower() not in doc.lower():
            fail(f"Item 303 record missing 2C documentation token: {tok!r}")

    for tok in (
        "$(TEST_BIN_DIR)/test_air_decode_semantic",
        "python3 -B tests/test_item303_semantic_audit.py",
        "test-item303-air-decode-semantic",
    ):
        if tok not in makefile:
            fail(f"Makefile missing Item 303 2C token: {tok!r}")
    if "test-item303-air-decode-semantic" not in makefile.split("check-wave18c:", 1)[1].split("\n", 1)[0]:
        fail("check-wave18c does not include test-item303-air-decode-semantic")
    if "item303-air-decode-semantic" not in ci:
        fail("offline CI catalog missing item303-air-decode-semantic")

    obj = ROOT / "build" / "tests" / "nvmtl_air_decode.o"
    if not obj.is_file():
        fail(f"missing decoder object for semantic symbol audit: {obj}")
    else:
        nm = shutil.which("nm") or "/usr/bin/nm"
        for args, label in ((["-g", str(obj)], "nm -g"), (["-u", str(obj)], "nm -u")):
            proc = subprocess.run([nm] + args, capture_output=True, text=True, cwd=ROOT, timeout=30)
            if proc.returncode != 0:
                fail(f"{label} failed on decoder object: {proc.stderr.strip()}")
                continue
            text = proc.stdout
            for sym in re.findall(r"(?m)^\s*(?:U\s+)?(?:[0-9A-Fa-f]+\s+[A-Za-z]\s+)?(_[A-Za-z0-9_$.@]+)\s*$", text):
                if re.search(r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|nvmtl_translate|xlate_|dlopen|dlsym|posix_spawn|air-opt", sym):
                    fail(f"{label}: forbidden symbol in decoder object: {sym}")
            if label == "nm -g":
                for sym in ("_nvmtl_air_decode_scan", "_nvmtl_air_decode_status_str",
                            "_nvmtl_air_decode_semantic", "_nvmtl_air_decode_to_text"):
                    if sym not in text:
                        fail(f"decoder object missing expected symbol: {sym}")
                for sym in re.findall(r"(?m)^[0-9A-Fa-f]+\s+[TDSB]\s+(\S+)\s*$", text):
                    if not sym.startswith("_nvmtl_air_decode_"):
                        fail(f"unexpected global symbol in decoder object: {sym}")

    if failures:
        for msg in failures:
            print(f"FAIL: {msg}", file=sys.stderr)
        print(f"test_item303_semantic_audit: {len(failures)} violation(s)", file=sys.stderr)
        return 1
    print("test_item303_semantic_audit: OK (2C minimal semantic subset, hand-authored fixtures, explicit invalid/matrix refusals, gate unwired, cache a1 frozen, static symbol audit clean; strictly offline)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
