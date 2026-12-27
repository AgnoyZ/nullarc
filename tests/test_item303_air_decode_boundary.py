#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 303 offline contract: original LLVM-free cold AIR decode boundary.

Verifies the smallest source-backed original C boundary implemented in
src/nmplugin/nvmtl_air_decode.{h,c}:
  - container/wrapper + bitstream record traversal source and hand-authored tests;
  - exact fail-closed unsupported-record rejection (no AIR semantic decode claim);
  - no runtime wiring, no gate/default/cache-namespace change, no legacy fallback change;
  - build.sh / Makefile / offline CI wiring and static symbol audit of the object.

Strictly CPU-only: no GPU/Metal/IOKit/LLVM calls, no live-state read/write.
"""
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
    test_c = read("tests/test_air_decode_bitstream.c")
    doc = read("docs/item303-llvm-free-air-decode.md")
    build_sh = read("src/nmplugin/build.sh")
    makefile = read("Makefile")
    ci = read("tools/nullarc_offline_ci.py")
    audit_tool = read("tools/audit_native_g2_dependencies.py")
    library_load = read("src/nmplugin/NVMTLLibraryLoad.m")
    cache_ver = read("src/nmplugin/nvmtl_cache_version.h")
    cache_rec = read("src/nmplugin/nvmtl_cache_rec.h")
    app_profile = read("src/nmplugin/nvmtl_app_profile.h")

    # --- Original boundary contract tokens ---
    for tok in (
        "#define NVMTL_AIR_DECODE_CONTRACT_VERSION 1u",
        "#define NVMTL_AIR_DECODE_MAX_INPUT_BYTES",
        "0xDEC04342u",
        "0x0B17C0DEu",
        "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD = -17",
        "NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH",
        "NVMTL_AIR_DECODE_ERR_OVERSIZE",
        "nvmtl_air_decode_scan(const uint8_t *air, size_t air_size,",
        "nvmtl_air_decode_status_str(int status)",
        "Supported AIR semantic records: none yet",
    ):
        if tok not in dec_h:
            fail(f"decoder header missing token: {tok!r}")
    for tok in (
        "nv_rd_bits",
        "nv_rd_vbr",
        "nv_rd_align32",
        "nv_parse_abbrev",
        "nv_decode_abbrev_record",
        "nv_decode_unabbrev_record",
        "nv_scan_block",
        "NV_ABBREV_ENTER_SUBBLOCK",
        "NV_ENC_ARRAY",
        "NV_ENC_BLOB",
        "NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID",
        "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD",
        "nv_set_err",
    ):
        if tok not in dec_c:
            fail(f"decoder source missing token: {tok!r}")

    # --- No LLVM/Vulkan/IOKit/dlopen/env/I/O in the decoder sources ---
    for name, text in (("nvmtl_air_decode.h", dec_h), ("nvmtl_air_decode.c", dec_c)):
        for bad, pat in (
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
            ("dlfcn include", r'#\s*include\s*[<"]dlfcn\.h'),
            ("spawn include", r'#\s*include\s*[<"]spawn\.h'),
        ):
            if re.search(pat, text):
                fail(f"{name} must not contain {bad}")
        for needle in ("libLLVM", "air-opt", "libvulkan", "libnvmtl_translate"):
            if needle in text:
                fail(f"{name} must not contain forbidden string {needle!r}")

    # --- No runtime wiring; gate remains unwired; legacy path untouched ---
    for p in sorted((ROOT / "src" / "nmplugin").iterdir()):
        if p.name in ("nvmtl_air_decode.c", "nvmtl_air_decode.h",
                      "nvmtl_air_gateway.c", "nvmtl_air_gateway.h",
                      "nvmtl_air_loader_strict.c", "nvmtl_air_loader_strict.h",
                      "nvmtl_air_strict_compile.c", "nvmtl_air_strict_compile.h"):
            continue
        if p.suffix not in (".c", ".h", ".m", ".mm"):
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        if p.name in ("nvmtl_air_constants.c", "nvmtl_air_constants.h"):
            for bad in ("nvmtl_air_decode_semantic", "nvmtl_air_decode_to_text",
                        "nvmtl_air_decode_scan", "nvmtl_air_decode_status_str",
                        "nvmtl_air_gateway", "nvmtl_air_loader_strict", "nvmtl_air_strict_"):
                if bad in text:
                    fail(f"constants module must not reference {bad}: {p.name}")
            continue
        if "nvmtl_air_decode" in text:
            fail(f"decoder must stay unwired; production file references it: {p.name}")
        if "nvmtl_air_constants" in text:
            fail(f"constants module must stay unwired; production file references it: {p.name}")
        if p.name != "nvmtl_g2_standalone_gate.h":
            if "NVMTL_RENDER_G2_STANDALONE" in text or "nvmtl_g2_standalone_parse_gate" in text:
                fail(f"standalone gate must remain unwired; production file references it: {p.name}")
    if "nvmtl_air_decode" in library_load:
        fail("NVMTLLibraryLoad.m must not call the new decoder")
    strict_c = read("src/nmplugin/nvmtl_air_loader_strict.c")
    strict_h = read("src/nmplugin/nvmtl_air_loader_strict.h")
    if "nvmtl_air_decode" in strict_c or "nvmtl_air_decode" in strict_h:
        fail("strict loader must not call the new decoder directly")
    if ("nvmtl_air_decode" in read("src/nmplugin/nvmtl_air_strict_compile.c") or
            "nvmtl_air_decode" in read("src/nmplugin/nvmtl_air_strict_compile.h")):
        fail("strict compile adapter must not call the new decoder directly")
    if "nullarc_air_gateway_bytes_to_text_auto(" not in strict_c:
        fail("strict loader must route through the gateway auto entry")
    for anchor in ("air-runtime/libLLVM.dylib", "LLVMParseBitcodeInContext2", "NVMTL_AIR_OPT"):
        if anchor not in library_load:
            fail(f"legacy cold-decode anchor missing from NVMTLLibraryLoad.m: {anchor!r}")

    # --- Cache namespace/version implications frozen ---
    if '#define NVMTL_CACHE_CONTRACT_VERSION "a1"' not in cache_ver:
        fail("NVMTL_CACHE_CONTRACT_VERSION must remain a1 (no cache bump without wiring)")
    if "NVMTL_CACHE_KIND_AIR_TEXT = 3" not in cache_rec:
        fail("NVMTL_CACHE_KIND_AIR_TEXT must remain kind 3")
    if 'nvmtl_profile_air_leaf' not in app_profile or '"%s.%s.%s.cll"' not in app_profile:
        fail("AIR text cache leaf format changed")
    if "nvmtl_cache_load_record(cache, NVMTL_CACHE_KIND_AIR_TEXT, NVMTL_AIR_TEXT_MAX_BYTES, NO)" not in library_load:
        fail("legacy AIR text cache lookup changed")
    if "nvmtl_cache_" in dec_c:
        fail("decoder must not touch cache records yet; a future standalone namespace is required")

    # --- Build wiring / recipe ---
    for tok in ("nvmtl_air_decode", '"$OUT/nvmtl_air_decode.o"'):
        if tok not in build_sh:
            fail(f"src/nmplugin/build.sh missing decoder wiring: {tok!r}")
    if re.search(r"(?:^|\s)-lLLVM\b", build_sh) or re.search(r"(?:^|\s)-lvulkan", build_sh):
        fail("build.sh must not link LLVM or Vulkan directly")
    for tok in (
        "$(TEST_BIN_DIR)/nvmtl_air_decode.o",
        "$(TEST_BIN_DIR)/test_air_decode_bitstream",
        "python3 -B tests/test_item303_air_decode_boundary.py",
        "test-item303-air-decode-bitstream",
    ):
        if tok not in makefile:
            fail(f"Makefile missing Item 303 wiring token: {tok!r}")
    if "test-item303-air-decode-bitstream" not in makefile.split("check-wave18c:", 1)[1].split("\n", 1)[0]:
        fail("check-wave18c does not include test-item303-air-decode-bitstream")
    if "item303-air-decode-bitstream" not in ci:
        fail("offline CI catalog missing item303 suite")
    if "nvmtl_air_decode.c" not in audit_tool or "nvmtl_air_decode.h" not in audit_tool:
        fail("dependency audit tool does not include decoder sources")
    for tok in (
        "NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD",
        "NVMTL_AIR_DECODE_ERR_TRUNCATED",
        "NVMTL_AIR_DECODE_ERR_OVERSIZE",
        "NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH",
        "NVMTL_AIR_DECODE_ERR_BAD_ABBREV",
        "test_blockinfo_abbrev_operands",
        "test_unsupported_records",
        "bw_begin_block",
    ):
        if tok not in test_c:
            fail(f"hand-authored fixture test missing token: {tok!r}")
    for tok in ("supported", "cache", "a1", "not wired", "semantic"):
        if tok.lower() not in doc.lower():
            fail(f"Item 303 record missing documentation token: {tok!r}")

    # --- Static symbol audit of the compiled production object ---
    obj = ROOT / "build" / "tests" / "nvmtl_air_decode.o"
    if not obj.is_file():
        fail(f"missing decoder object for symbol audit: {obj} (run make test-item303-air-decode-bitstream)")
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
                if "_nvmtl_air_decode_scan" not in text or "_nvmtl_air_decode_status_str" not in text:
                    fail("decoder object missing expected exported symbols")
                defined = re.findall(r"(?m)^[0-9A-Fa-f]+\s+[TDSB]\s+(\S+)\s*$", text)
                for sym in defined:
                    if not sym.startswith("_nvmtl_air_decode_"):
                        fail(f"unexpected global symbol in decoder object: {sym}")

    if failures:
        for msg in failures:
            print(f"FAIL: {msg}", file=sys.stderr)
        print(f"test_item303_air_decode_boundary: {len(failures)} violation(s)", file=sys.stderr)
        return 1
    print("test_item303_air_decode_boundary: OK (original C boundary, fail-closed records, gate unwired, cache a1 frozen, static symbol audit clean; strictly offline)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
