#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 317 standalone AIR cold/warm byte-to-text gateway runner.

Builds and runs, strictly CPU-only and in fresh hermetic temp directories:
  * tests/test_item317_air_cache_gateway.c under ASan/UBSan with a counting
    decoder wrapper (proves warm hits bypass the decoder and failures have no
    runtime/tool fallback);
  * the standalone versioned dylib via tools/item317_air_cache_gateway/
    build_gateway.sh, checked with nm/otool, the repository dependency audit
    artifact mode and a separate C ABI link/import consumer;
  * optional real CPU frontend compilation/parity when MESA_DIR/MESA_BUILD
    point at an external built Mesa tree (the item312 build_dylib.sh path);
  * source/static audits for no production wiring, no forbidden dependency or
    dynamic-loader/subprocess/LLVM/Vulkan/IOKit tokens, frozen legacy cache
    contract and distinct gateway namespace.

Run with `nice -n 15 python3 -B tests/test_item317_air_cache_gateway.py`.
"""
from __future__ import annotations

import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
TEST_C = ROOT / "tests" / "test_item317_air_cache_gateway.c"
LINK_C = ROOT / "tests" / "test_item317_air_gateway_link.c"
GATEWAY_C = ROOT / "src/nmplugin/nvmtl_air_gateway.c"
GATEWAY_H = ROOT / "src/nmplugin/nvmtl_air_gateway.h"
DECODER_C = ROOT / "src/nmplugin/nvmtl_air_decode.c"
BUILD_GATEWAY = ROOT / "tools/item317_air_cache_gateway/build_gateway.sh"
BUILD_DYLIB = ROOT / "tools/stage3_air_nir_poc/build_dylib.sh"

# Same loader/native dependencies Item 312 links for the real frontend path.
FRONTEND_SOURCES = (
    "src/nmplugin/nvmtl_air_decode.c",
    "src/nmplugin/nvmtl_air_nir_loader.c",
    "src/nmplugin/nvmtl_pm4_compute.c",
    "src/nmplugin/nvmtl_native_compute.c",
    "src/nmplugin/nvmtl_native_render_g2_runtime.c",
    "src/nmplugin/nvmtl_g2_pipeline_shape.c",
    "src/nmplugin/nvmtl_g2_backend_ops.c",
    "src/nmplugin/nvmtl_g2_runtime_adapter.c",
    "src/nmplugin/nvmtl_g2_shape_fb_map.c",
)

EXPECTED_EXPORTS = {
    "_nullarc_air_gateway_abi_version",
    "_nullarc_air_gateway_status_str",
    "_nullarc_air_gateway_guard_reason_str",
    "_nullarc_air_gateway_cache_lookup_str",
    "_nullarc_air_gateway_cache_store_str",
    "_nullarc_air_gateway_cache_reason_str",
    "_nullarc_air_gateway_bytes_to_text",
    "_nullarc_air_gateway_bytes_to_text_auto",
    "_nullarc_air_gateway_free",
    "_nullarc_air_gateway_cache_key",
    "_nullarc_air_gateway_cache_key_auto",
}

FORBIDDEN_IMPORT_RE = re.compile(
    r"^(?:_?)(?:dlopen|dlsym|posix_spawn[A-Za-z0-9_]*|popen|system|execve|execl|execv|fork|"
    r"vfork|LLVM[A-Za-z0-9_]*|vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*|"
    r"xlate_[A-Za-z0-9_]*)$"
)
FORBIDDEN_DEP_SUBSTRINGS = (
    "libvulkan", "libLLVM", "air-runtime/libLLVM", "air-opt", "libnvmtl_translate",
    "vulkan", "Vulkan", "LLVM", "radeon", "Radeon", "turnip", "Turnip", "Metal", "IOKit",
)


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def run(cmd, *, env=None, cwd=ROOT, timeout=900):
    return subprocess.run(
        [str(c) for c in cmd],
        cwd=str(cwd),
        env=env,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        timeout=timeout,
    )


def fail(msg: str) -> None:
    print(f"test_item317_air_cache_gateway: FAIL: {msg}", file=sys.stderr)


def audit_sources(failures: list[str]) -> None:
    gate_h = GATEWAY_H.read_text(encoding="utf-8")
    gate_c = GATEWAY_C.read_text(encoding="utf-8")
    strict_c = read("src/nmplugin/nvmtl_air_loader_strict.c")
    strict_h = read("src/nmplugin/nvmtl_air_loader_strict.h")
    makefile = read("Makefile")
    ci = read("tools/nullarc_offline_ci.py")
    audit_tool = read("tools/audit_native_g2_dependencies.py")
    library_load = read("src/nmplugin/NVMTLLibraryLoad.m")
    cache_ver = read("src/nmplugin/nvmtl_cache_version.h")
    cache_rec = read("src/nmplugin/nvmtl_cache_rec.h")
    build_sh = read("src/nmplugin/build.sh")

    for tok in (
        "#define NVMTL_AIR_GATEWAY_ABI_VERSION      3u",
        "#define NVMTL_AIR_GATEWAY_DECODER_REVISION 4u",
        "#define NVMTL_AIR_GATEWAY_DECODER_ID_V3    0x00010004u",
        "#define NVMTL_AIR_GATEWAY_CACHE_NAMESPACE  \"air-cache-gateway-v3\"",
        "#define NVMTL_AIR_GATEWAY_CACHE_EXT        \".airgw\"",
        "#define NVMTL_AIR_GATEWAY_RECORD_KIND      0x4759u",
        "#define NVMTL_AIR_GATEWAY_PAYLOAD_MAGIC    \"AGW3\"",
        "#define NVMTL_AIR_GATEWAY_PAYLOAD_VERSION  3u",
        "#define NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES 512u",
        "nullarc_air_gateway_abi_version(void)",
        "nullarc_air_gateway_bytes_to_text(",
        "nullarc_air_gateway_bytes_to_text_auto(",
        "nullarc_air_gateway_cache_key(",
        "nullarc_air_gateway_cache_key_auto(",
        "NVMTL_AIR_GATEWAY_GUARD_NAME",
        "NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY",
        "isolated versioned C ABI",
        "constant VS/PS",
        "expected_stage",
    ):
        if tok not in gate_h:
            failures.append(f"gateway header missing token: {tok!r}")
    for tok in (
        "nvmtl_air_decode_semantic(air, air_size",
        "nvmtl_air_decode_semantic_ex(air, air_size",
        "NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR",
        "nvmtl_air_decode_to_text(mod, text",
        "nvmtl_cache_encode(",
        "nvmtl_cache_decode(",
        "nvmtl_cache_read_file(",
        "nvmtl_cache_write_atomic(",
        "gw_guard_module(",
        "gw_guard_vertex_output(",
        "gw_guard_fragment_buffer_desc(",
        "gw_validate_cached_text(",
        "gw_payload_validate(",
        "NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY",
        "NVMTL_AIR_GATEWAY_GUARD_RETURN",
        "NVMTL_AIR_GATEWAY_GUARD_METADATA",
        "size != 4",
        "align != 4",
        "size != 16",
        "align != 16",
        "rt != 0",
        "nullarc_air_gateway_bytes_to_text_auto",
        "nullarc_air_gateway_free",
    ):
        if tok not in gate_c:
            failures.append(f"gateway source missing token: {tok!r}")

    for name, text in (("nvmtl_air_gateway.h", gate_h), ("nvmtl_air_gateway.c", gate_c),
                       ("nvmtl_air_loader_strict.h", strict_h),
                       ("nvmtl_air_loader_strict.c", strict_c)):
        for bad, pat in (
            ("dlopen call", r"\bdlopen\s*\("),
            ("dlsym call", r"\bdlsym\s*\("),
            ("posix_spawn call", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
            ("popen/system call", r"\b(?:popen|system)\s*\("),
            ("getenv call", r"\bgetenv\s*\("),
            ("setenv call", r"\bsetenv\s*\("),
            ("unsetenv call", r"\bunsetenv\s*\("),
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
                failures.append(f"{name} must not contain {bad}")
        for needle in ("libLLVM", "air-opt", "libvulkan", "libnvmtl_translate",
                       "NVMTL_CACHE_KIND_AIR_TEXT", "nvmtl_xlate_ready"):
            if needle in text:
                failures.append(f"{name} must not reference {needle!r}")
    for tok in (
        "NVMTL_AIR_STRICT_ENV \"NVMTL_AIR_STRICT\"",
        "nvmtl_air_strict_gate_selected(const char *value)",
        "nvmtl_air_strict_air_to_text(",
        "nvmtl_air_strict_air_to_text_expected(",
        "nvmtl_air_strict_result_free(",
        "nvmtl_air_strict_stage_from_name(const char *stage_name)",
    ):
        if tok not in strict_h:
            failures.append(f"strict loader header missing token: {tok!r}")
    for tok in (
        "nullarc_air_gateway_bytes_to_text_auto(",
        "nullarc_air_gateway_free(&result->gw)",
        "strcmp(result->gw.entry_name, entry_name)",
        "NVMTL_AIR_GATEWAY_GUARD_STAGE",
    ):
        if tok not in strict_c:
            failures.append(f"strict loader source missing token: {tok!r}")

    # Scoped production wiring: only NVMTLLibraryLoad.m may call the strict
    # loader entry; only the strict loader may call the gateway; only the
    # gateway may call the decoder. No other production file may reference any
    # of them. No broad exceptions.
    strict_tokens = ("nvmtl_air_loader_strict", "nvmtl_air_strict_")
    gateway_tokens = ("nvmtl_air_gateway", "nullarc_air_gateway", "NVMTL_AIR_GATEWAY")
    for p in sorted((ROOT / "src" / "nmplugin").iterdir()):
        if p.suffix not in (".c", ".h", ".m", ".mm"):
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        if p.name in ("nvmtl_air_decode.c", "nvmtl_air_decode.h"):
            continue
        if p.name == "nvmtl_air_gateway.c" or p.name == "nvmtl_air_gateway.h":
            continue
        if p.name in ("nvmtl_air_loader_strict.c", "nvmtl_air_loader_strict.h",
                      "nvmtl_air_strict_compile.c", "nvmtl_air_strict_compile.h"):
            if "nvmtl_air_decode" in text:
                failures.append(f"strict loader/compile must not call the decoder directly: {p.name}")
            continue
        if p.name == "NVMTLLibraryLoad.m":
            if "nvmtl_air_decode_semantic" in text or "nvmtl_air_decode_to_text" in text:
                failures.append("NVMTLLibraryLoad.m must not call the semantic decoder directly")
            if "nvmtl_air_gateway" in text or "nullarc_air_gateway" in text:
                failures.append("NVMTLLibraryLoad.m must call the strict loader wrapper, not the gateway directly")
            continue
        if p.name == "NVMTLGL.m":
            if "nvmtl_gl_ready" not in text or "if (nvmtl_air_strict_enabled())" not in text:
                failures.append("NVMTLGL.m must disable its indirect libLLVM GL lowering in strict mode")
            if "nvmtl_air_decode_semantic" in text or "nvmtl_air_decode_to_text" in text:
                failures.append("NVMTLGL.m must not call the semantic decoder directly")
            continue
        if any(tok in text for tok in gateway_tokens):
            failures.append(f"gateway must stay behind the scoped loader; production file references it: {p.name}")
        if any(tok in text for tok in strict_tokens):
            failures.append(f"strict loader must stay scoped to NVMTLLibraryLoad.m; production file references it: {p.name}")
        if "nvmtl_air_decode_semantic" in text or "nvmtl_air_decode_to_text" in text:
            failures.append(f"unexpected decoder consumer in production file: {p.name}")

    if '"-DNVMTL_AIR_STRICT"' in build_sh or "nvmtl_air_gateway" not in build_sh:
        failures.append("build.sh must compile/link the gateway and strict loader sources")
    for tok in ("nvmtl_air_gateway", "nvmtl_air_loader_strict", "nvmtl_air_strict_compile",
                '"$OUT/nvmtl_air_gateway.o"', '"$OUT/nvmtl_air_loader_strict.o"',
                '"$OUT/nvmtl_air_strict_compile.o"'):
        if tok not in build_sh:
            failures.append(f"build.sh missing Item 318 build token: {tok!r}")

    # Loader wiring and ordering: gateway/strict loader before legacy cache,
    # LLVM and air-opt; compile entry calls gateway before translation.
    for tok in (
        '#include "nvmtl_air_loader_strict.h"',
        "nvmtl_air_strict_gate_selected(getenv(NVMTL_AIR_STRICT_ENV))",
        "nvmtl_air_strict_air_to_text(",
        "nvmtl_air_strict_air_to_text_expected(",
        "nvmtl_air_strict_result_free(",
        "nvmtl_air_strict_stage_from_name(",
        '#include "nvmtl_air_strict_compile.h"',
        "nvmtl_air_strict_compile_expected(",
        "nvmtl_air_strict_compile_serialize(",
        "nvmtl_air_strict_compile_result_free(",
        "strict AIR: function constant specialization is not supported",
        "legacy translator dlopen refused",
        "if (!nvmtl_air_strict_enabled() && !nvmtl_xlate_ready()) return nil;",
        "if (nvmtl_air_strict_enabled()) {\n        static _Atomic int said;",
        "if (nvmtl_air_strict_enabled()) return NO;",
        "if (nvmtl_air_strict_enabled()) {\n        NSMutableArray *rec = [NSMutableArray new]",
    ):
        if tok not in library_load:
            failures.append(f"NVMTLLibraryLoad.m missing Item 318 strict wiring token: {tok!r}")
    totext_pos = library_load.find("static NSString *nvmtl_air_to_text(NSData *air) {")
    strict_pos = library_load.find("nvmtl_air_strict_to_text(air, nil, nil)", totext_pos)
    legacy_cache_pos = library_load.find("nvmtl_aircache_path(air)", totext_pos)
    llvm_pos = library_load.find("nvmtl_air_in_memory(air)", totext_pos)
    airopt_pos = library_load.find("nvmtl_run_air_opt(", totext_pos)
    if not (totext_pos >= 0 and strict_pos > totext_pos and
            legacy_cache_pos > strict_pos and llvm_pos > strict_pos and airopt_pos > strict_pos):
        failures.append("NVMTLLibraryLoad.m strict branch must run before legacy cache/LLVM/air-opt edges")
    compile_pos = library_load.find("NSData *nvmtl_compile_library_entry(")
    compile_strict = library_load.find("nvmtl_air_strict_compile_expected(", compile_pos)
    compile_xlate = library_load.find("xlate(ll.UTF8String", compile_pos)
    compile_ready = library_load.find("nvmtl_xlate_ready()", compile_pos)
    if not (compile_pos >= 0 and compile_strict > compile_pos and
            compile_xlate > compile_strict and compile_ready > compile_strict):
        failures.append("compile entry must call the strict compile adapter before xlate_ready/translation")
    xlate_fn = library_load.find("static int nvmtl_xlate_ready(void) {")
    xlate_guard = library_load.find("if (nvmtl_air_strict_enabled())", xlate_fn)
    xlate_dlopen = library_load.find("dlopen(xpath", xlate_fn)
    if not (xlate_fn >= 0 and xlate_guard > xlate_fn and xlate_dlopen > xlate_guard):
        failures.append("nvmtl_xlate_ready must refuse legacy translator dlopen in strict mode")
    airopt_fn = library_load.find("static BOOL nvmtl_run_air_opt(")
    airopt_guard = library_load.find("if (nvmtl_air_strict_enabled()) return NO;", airopt_fn)
    airopt_spawn = library_load.find("posix_spawn(&child", airopt_fn)
    if not (airopt_fn >= 0 and airopt_guard > airopt_fn and airopt_spawn > airopt_guard):
        failures.append("nvmtl_run_air_opt must refuse air-opt spawn in strict mode")
    llvm_fn = library_load.find("static BOOL nvmtl_bitcode_reader_ready(void) {")
    llvm_guard = library_load.find("if (nvmtl_air_strict_enabled()) return NO;", llvm_fn)
    llvm_dlopen = library_load.find("dlopen(path.fileSystemRepresentation", llvm_fn)
    if not (llvm_fn >= 0 and llvm_guard > llvm_fn and llvm_dlopen > llvm_guard):
        failures.append("nvmtl_bitcode_reader_ready must refuse libLLVM dlopen in strict mode")
    if "nvmtl_native_optin_apply" in library_load and "NVMTL_AIR_STRICT" in library_load.split("static const struct { const char *key; const char *val; int use_progname; } defaults[] = {", 1)[1].split("};", 1)[0]:
        failures.append("NVMTL_AIR_STRICT must not be auto-enabled by the native opt-in defaults table")

    for anchor in ("air-runtime/libLLVM.dylib", "LLVMParseBitcodeInContext2", "NVMTL_AIR_OPT"):
        if anchor not in library_load:
            failures.append(f"legacy cold-decode anchor missing from NVMTLLibraryLoad.m: {anchor!r}")
    if '#define NVMTL_CACHE_CONTRACT_VERSION "a1"' not in cache_ver:
        failures.append("NVMTL_CACHE_CONTRACT_VERSION must remain a1")
    if "NVMTL_CACHE_KIND_AIR_TEXT = 3" not in cache_rec:
        failures.append("NVMTL_CACHE_KIND_AIR_TEXT must remain kind 3")
    if "nvmtl_cache_load_record(cache, NVMTL_CACHE_KIND_AIR_TEXT, NVMTL_AIR_TEXT_MAX_BYTES, NO)" not in library_load:
        failures.append("legacy AIR text cache lookup changed")

    # Narrow consumer allowlist updates in the Item 303/316 audits; other rules stay intact.
    sem_audit = read("tests/test_item303_semantic_audit.py")
    bound_audit = read("tests/test_item303_air_decode_boundary.py")
    for label, txt in (("semantic audit", sem_audit), ("boundary audit", bound_audit)):
        if '"nvmtl_air_gateway.c", "nvmtl_air_gateway.h"' not in txt:
            failures.append(f"Item 303 {label} missing narrow gateway consumer allowlist")
        if "nvmtl_air_loader_strict.c" not in txt or "nvmtl_air_loader_strict.h" not in txt:
            failures.append(f"Item 303 {label} missing narrow strict loader allowlist")
    item316_audit = read("tests/test_item316_air_real_decode.py")
    for tok in ("nvmtl_air_loader_strict.c", "nvmtl_air_loader_strict.h",
                "nvmtl_air_decode_semantic_ex", "NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR"):
        if tok not in item316_audit:
            failures.append(f"Item 316 consumer audit missing Item 318 allowlist token: {tok!r}")

    # Gateway/decoder/strict loader included in the dependency audit core set.
    for rel in ("src/nmplugin/nvmtl_air_gateway.c", "src/nmplugin/nvmtl_air_gateway.h",
                "src/nmplugin/nvmtl_air_loader_strict.c", "src/nmplugin/nvmtl_air_loader_strict.h",
                "src/nmplugin/nvmtl_air_strict_compile.c", "src/nmplugin/nvmtl_air_strict_compile.h"):
        if f'"{rel}"' not in audit_tool:
            failures.append(f"dependency audit missing core file {rel}")

    # Dedicated build/link target, test runner and CI catalog wiring.
    for tok in (
        "build-item317-air-cache-gateway",
        "test-item317-air-cache-gateway",
        "tools/item317_air_cache_gateway/build_gateway.sh",
        "tests/test_item317_air_cache_gateway.py",
        "test-item318-air-strict-loader",
        "tests/test_item318_air_strict_loader.py",
    ):
        if tok not in makefile:
            failures.append(f"Makefile missing Item 317/318 token: {tok!r}")
    if not re.search(r"(?m)^check-wave18c:\s*test-item317-air-cache-gateway\s*$", makefile):
        failures.append("check-wave18c missing separate Item 317 prerequisite line")
    if not re.search(r"(?m)^check-wave18c:\s*test-item318-air-strict-loader\s*$", makefile):
        failures.append("check-wave18c missing separate Item 318 prerequisite line")
    if "item317-air-cache-gateway" not in ci:
        failures.append("offline CI catalog missing item317-air-cache-gateway")
    if "item318-air-strict-loader" not in ci:
        failures.append("offline CI catalog missing item318-air-strict-loader")
    if "NVMTL_AIR_STRICT" not in ci:
        failures.append("offline CI STRIPPED_ENV_VARS must include NVMTL_AIR_STRICT")
    doc = read("docs/item317-air-cache-gateway.md")
    for tok in (
        "Item 317",
        "air-cache-gateway-v3", "0x00010004",
        "NVMTL_AIR_GATEWAY_RECORD_KIND",
        "cold",
        "warm",
        "bypass",
        "corruption",
        "concurrent",
        "unwritable",
        "legacy",
        "ASan/UBSan",
        "Mesa",
        "Item 318",
        "trusted local cache boundary",
        "0x00010003",
        "size/alignment",
    ):
        if tok.lower() not in doc.lower():
            failures.append(f"Item 317 doc missing token: {tok!r}")


def parse_nm_defined(text: str) -> set[str]:
    syms: set[str] = set()
    for line in text.splitlines():
        parts = line.split()
        if not parts:
            continue
        sym = parts[-1]
        if sym.startswith("_") and re.match(r"^[0-9A-Fa-f]+\s+[A-Za-z]\s+", line):
            syms.add(sym)
        elif re.match(r"^_?[A-Za-z0-9_$.]+$", sym) and len(parts) == 1:
            syms.add(sym)
    return syms


def parse_nm_undefined(text: str) -> set[str]:
    syms: set[str] = set()
    for line in text.splitlines():
        s = line.strip()
        if not s:
            continue
        m = re.match(r"^\s*U\s+(\S+)\s*$", line)
        if m:
            syms.add(m.group(1))
            continue
        m = re.match(r"^\s*(\S+)\s+\(undefined\).*$", line)
        if m:
            syms.add(m.group(1))
            continue
        # Mach-O `nm -u` prints one bare symbol per line without the U column.
        tok = s.split()[-1]
        if tok.startswith("_") and len(s.split()) == 1:
            syms.add(tok)
    return syms


def audit_standalone_dylib(dylib: pathlib.Path, tmp: pathlib.Path, failures: list[str]) -> None:
    ot = run(["otool", "-L", str(dylib)])
    if ot.returncode != 0:
        failures.append(f"otool -L failed: {ot.stdout.strip()}")
    else:
        deps = []
        for line in ot.stdout.splitlines():
            m = re.match(r"^\s+(\S+)\s+\(compatibility version", line)
            if m:
                deps.append(m.group(1))
        if not deps:
            failures.append("otool -L produced no dependencies")
        for dep in deps:
            if dep == "@rpath/libnullarc_air_gateway.dylib":
                continue
            if not dep.startswith(("/usr/lib/", "/System/Library/")):
                failures.append(f"unexpected dylib dependency: {dep!r}")
            for needle in FORBIDDEN_DEP_SUBSTRINGS:
                if needle in dep:
                    failures.append(f"forbidden dylib dependency {dep!r} matches {needle!r}")
        print(f"  otool -L deps: {', '.join(deps)}")

    exp = run(["nm", "-gU", str(dylib)])
    if exp.returncode != 0:
        failures.append(f"nm -gU failed: {exp.stdout.strip()}")
    else:
        defined = parse_nm_defined(exp.stdout)
        visible = {s for s in defined if s.startswith("_nullarc_air_gateway_")}
        if visible != EXPECTED_EXPORTS:
            failures.append(
                f"dylib exports mismatch: got={sorted(visible)} expected={sorted(EXPECTED_EXPORTS)}"
            )
        for sym in defined:
            if sym.startswith("_nvmtl_air_decode_") or sym.startswith("_nvmtl_cache_"):
                failures.append(f"dylib unexpectedly exports internal symbol {sym}")
            if sym.startswith("_nvmtl_") and sym not in EXPECTED_EXPORTS:
                failures.append(f"dylib unexpectedly exports nvmtl symbol {sym}")
        print(f"  nm -gU exported: {len(visible)} gateway ABI symbols")

    undef = run(["nm", "-u", str(dylib)])
    if undef.returncode != 0:
        failures.append(f"nm -u failed: {undef.stdout.strip()}")
    else:
        usyms = parse_nm_undefined(undef.stdout)
        for sym in sorted(usyms):
            if FORBIDDEN_IMPORT_RE.match(sym) or sym.startswith("_nvmtl_air_decode"):
                failures.append(f"forbidden undefined/imported symbol in dylib: {sym}")
        if not usyms:
            failures.append("nm -u produced no imported symbols")
        print(f"  nm -u imports: {len(usyms)} system symbols")

    # Repository dependency audit artifact mode.
    audit = run([sys.executable, "-B", "tools/audit_native_g2_dependencies.py",
                 "--format", "json", "--artifact", f"dylib={dylib}"])
    if audit.returncode != 0:
        failures.append(f"dependency audit artifact mode failed: {audit.stdout.strip()}")
    else:
        try:
            data = json.loads(audit.stdout)
            if not data.get("ok"):
                failures.append(f"dependency audit artifact report not ok: {data.get('violations')}")
        except json.JSONDecodeError as exc:
            failures.append(f"dependency audit artifact JSON malformed: {exc}")

    # Separate C consumer links against the shared dylib only.
    link_bin = tmp / "test_item317_air_gateway_link"
    link_cmd = [
        os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1",
        "-Isrc/nmplugin", str(LINK_C), str(dylib),
        f"-Wl,-rpath,{tmp}", "-o", str(link_bin),
    ]
    proc = run(link_cmd)
    if proc.returncode != 0:
        failures.append(f"standalone C ABI link consumer failed to build: {proc.stdout.strip()}")
    else:
        env = {"PATH": "/usr/bin:/bin:/usr/sbin:/sbin", "HOME": str(tmp),
               "DYLD_LIBRARY_PATH": str(tmp)}
        r = run([str(link_bin)], env=env)
        if r.returncode != 0:
            failures.append(f"standalone C ABI link consumer failed: rc={r.returncode} {r.stdout.strip()}")
        else:
            print("  standalone C ABI link consumer: OK")


def main() -> int:
    failures: list[str] = []
    audit_sources(failures)

    build_root = ROOT / "build"
    build_root.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item317-air-gateway-", dir=str(build_root)))
    tmp_root = tmp / "work"
    tmp_root.mkdir()
    try:
        env = dict(os.environ)
        env["ASAN_OPTIONS"] = "detect_leaks=0"
        cc = os.environ.get("CC", "cc")

        gateway_obj = tmp / "gateway_test.o"
        compile_gateway = [
            cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-Isrc/nmplugin",
            "-Dnvmtl_air_decode_semantic=gw_test_decode_semantic",
            "-Dnvmtl_air_decode_semantic_ex=gw_test_decode_semantic_ex",
            "-Dnvmtl_air_decode_to_text=gw_test_decode_to_text",
            "-c", "src/nmplugin/nvmtl_air_gateway.c", "-o", str(gateway_obj),
        ]
        proc = run(compile_gateway)
        if proc.returncode != 0:
            fail(f"gateway test object build failed:\n{proc.stdout}")
            return 1

        binary = tmp / "test_item317_air_cache_gateway"
        compile_cmd = [
            cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-ffunction-sections", "-fdata-sections", "-Isrc/nmplugin",
            str(TEST_C), str(gateway_obj), *FRONTEND_SOURCES,
            "-Wl,-dead_strip", "-o", str(binary),
        ]
        proc = run(compile_cmd)
        if proc.returncode != 0:
            fail(f"C harness build failed:\n{proc.stdout}")
            return 1

        # Standalone dylib build + import/export/link audit.
        gw_dylib = tmp / "libnullarc_air_gateway.dylib"
        proc = run(["sh", str(BUILD_GATEWAY), str(gw_dylib)], env=env)
        if proc.returncode != 0 or not gw_dylib.is_file():
            fail(f"standalone gateway dylib build failed:\n{proc.stdout}")
            return 1
        print(f"  built standalone dylib: {gw_dylib.name} ({gw_dylib.stat().st_size} bytes)")
        audit_standalone_dylib(gw_dylib, tmp, failures)

        # Dependency source audit checks gateway core files.
        audit_src = run([sys.executable, "-B", "tools/audit_native_g2_dependencies.py",
                         "--format", "json"])
        if audit_src.returncode != 0:
            failures.append(f"dependency source audit failed: {audit_src.stdout.strip()}")
        else:
            try:
                data = json.loads(audit_src.stdout)
                if not data.get("ok"):
                    failures.append("dependency source audit not ok")
                core = data.get("standalone_core", {})
                for rel in ("src/nmplugin/nvmtl_air_gateway.c", "src/nmplugin/nvmtl_air_gateway.h"):
                    if rel not in core or not core[rel].get("ok"):
                        failures.append(f"dependency source audit missing/not clean: {rel}")
            except json.JSONDecodeError as exc:
                failures.append(f"dependency source audit JSON malformed: {exc}")

        mesa_dir = os.environ.get("MESA_DIR", "").strip()
        mesa_build = os.environ.get("MESA_BUILD", "").strip()
        if mesa_dir and not mesa_build:
            mesa_build = str(pathlib.Path(mesa_dir) / "build")
        frontend_dylib = None
        if mesa_dir:
            frontend_dylib = tmp / "libnullarc_air_nir.dylib"
            genv = dict(env)
            genv["MESA_DIR"] = mesa_dir
            genv["MESA_BUILD"] = mesa_build
            genv["TMPDIR"] = str(tmp)
            proc = run(["sh", str(BUILD_DYLIB), str(frontend_dylib)], env=genv)
            if proc.returncode != 0 or not frontend_dylib.is_file():
                fail(f"could not build libnullarc_air_nir.dylib from MESA_DIR/MESA_BUILD:\n{proc.stdout}")
                return 1

        test_cmd = [str(binary), str(tmp_root)]
        if frontend_dylib:
            test_cmd.append(str(frontend_dylib))
        proc = run(test_cmd, env=env)
        if proc.returncode != 0:
            fail(f"C harness failed:\n{proc.stdout}")
            return 1
        if "SKIP frontend" in proc.stdout and frontend_dylib is not None:
            fail("frontend compile checks skipped despite MESA_DIR being set")
            return 1
        print(proc.stdout.strip())

        if failures:
            for f in failures:
                fail(f)
            print(f"test_item317_air_cache_gateway: {len(failures)} failure(s)", file=sys.stderr)
            return 1

        if frontend_dylib is not None:
            print("test_item317_air_cache_gateway: OK (cold/warm cache, corruption/swap, concurrency, "
                  "bypass proof, standalone nm/otool/link audit + real AIR text frontend parity; "
                  "strictly CPU-only)")
        else:
            print("test_item317_air_cache_gateway: OK (cold/warm cache, corruption/swap, concurrency, "
                  "bypass proof, standalone nm/otool/link audit; frontend compile skipped: set "
                  "MESA_DIR/MESA_BUILD to the external Mesa build tree to enable it)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
