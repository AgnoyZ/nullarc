#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 309 stage 3B offline focused runner + source/symbol/dependency audit.

Builds and runs three strictly CPU-only ASan/UBSan C suites:
  1. tests/test_item309_g2_runtime_adapter.c
       real producer structs -> production adapter -> nvmtl_g2_backend_build_and_commit()
       + in-tree store adapter, missing-metadata and 4x zero-callback matrix;
  2. tests/test_item309_g2_differential.c
       adapter shape vs existing pure-C G2 classifier/emitter/helper contracts;
  3. tests/test_item309_g2_runtime_differential.c
       adapter vs the existing capture -> mock compile hook -> encode_pass_ib()
       CPU path (zero GPU submissions).

Audits the isolated production adapter plus stage 3A contracts:
  - allowed headers only, no Vulkan/SPIR-V/LLVM/RADV/translator/IOKit/Metal
    framework/dlopen/env/subprocess code or strings;
  - adapter object imports only libc stack/memory and the checked backend-ops
    entry point (no runtime/loader/translator symbols);
  - runtime wiring is scoped to nvmtl_native_render_g2_runtime.c (stage 3C); every other
    runtime/AIR/ObjC/gate file stays unwired; default-OFF standalone gate & frozen invariants unchanged;
  - test binary linked dependencies contain only system/sanitizer runtimes.

Strictly offline. No GPU/Metal/IOKit calls, no live-state reads/writes, no
subprocess other than the local compiler/nm/otool tools and the test binaries.
"""
from __future__ import annotations

import argparse
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent

STAGE3A_FILES = (
    "src/nmplugin/nvmtl_g2_pipeline_shape.h",
    "src/nmplugin/nvmtl_g2_pipeline_shape.c",
    "src/nmplugin/nvmtl_g2_backend_ops.h",
    "src/nmplugin/nvmtl_g2_backend_ops.c",
)
ADAPTER_FILES = (
    "src/nmplugin/nvmtl_g2_runtime_adapter.h",
    "src/nmplugin/nvmtl_g2_runtime_adapter.c",
)
FB_MAP_FILES = (
    "src/nmplugin/nvmtl_g2_shape_fb_map.h",
    "src/nmplugin/nvmtl_g2_shape_fb_map.c",
)
PROD_FILES = STAGE3A_FILES + ADAPTER_FILES + FB_MAP_FILES

TEST_ADAPTER = "tests/test_item309_g2_runtime_adapter.c"
TEST_DIFF = "tests/test_item309_g2_differential.c"
TEST_RTDIFF = "tests/test_item309_g2_runtime_differential.c"
TEST_FB = "tests/test_item309_g2_fb_map.c"
RUNNER = "tests/run_item309_g2_stage3b.sh"
DOC = "docs/item309-g2-stage3b-runtime-adapter.md"
DOC_FB = "docs/item309-g2-shape-fb-map.md"

ALLOWED_INCLUDES = {
    "nvmtl_g2_pipeline_shape.h": {"<stddef.h>", "<stdint.h>"},
    "nvmtl_g2_pipeline_shape.c": {
        '"nvmtl_g2_pipeline_shape.h"', "<stdarg.h>", "<stdio.h>", "<string.h>",
    },
    "nvmtl_g2_backend_ops.h": {
        "<stddef.h>", "<stdint.h>", '"nvmtl_g2_pipeline_shape.h"',
    },
    "nvmtl_g2_backend_ops.c": {
        '"nvmtl_g2_backend_ops.h"', "<stdarg.h>", "<stdio.h>", "<string.h>",
    },
    "nvmtl_g2_runtime_adapter.h": {
        "<stddef.h>", "<stdint.h>",
        '"nvmtl_g2_backend_ops.h"', '"nvmtl_g2_pipeline_shape.h"',
        '"nvmtl_native_render_g1_runtime.h"',
        '"nvmtl_native_render_g2_runtime.h"',
    },
    "nvmtl_g2_runtime_adapter.c": {
        '"nvmtl_g2_runtime_adapter.h"', "<stdarg.h>", "<stdio.h>", "<string.h>",
    },
    "nvmtl_g2_shape_fb_map.h": {
        "<stddef.h>", "<stdint.h>",
        '"nvmtl_g2_pipeline_shape.h"', '"nvmtl_native_render_g2_runtime.h"',
    },
    "nvmtl_g2_shape_fb_map.c": {
        '"nvmtl_g2_shape_fb_map.h"', "<stdarg.h>", "<stdio.h>", "<string.h>",
    },
}

FORBIDDEN_CODE_PATTERNS = (
    ("dlopen", re.compile(r"\bdlopen\s*\(")),
    ("dlsym", re.compile(r"\bdlsym\s*\(")),
    ("posix_spawn", re.compile(r"\bposix_spawn[A-Za-z0-9_]*\s*\(")),
    ("popen_or_system", re.compile(r"\b(?:popen|system)\s*\(")),
    ("env_read", re.compile(r"\b(?:getenv|setenv|unsetenv)\s*\(")),
    ("vulkan_call", re.compile(r"\b(?:vk[A-Z][A-Za-z0-9_]*|Vulkan[A-Za-z0-9_]*|vulkan[A-Za-z0-9_]*)\s*\(")),
    ("llvm_call", re.compile(r"\bLLVM[A-Za-z0-9_]*\s*\(")),
    ("spirv_symbol", re.compile(r"\b(?:SPIRV|Spirv|spirv|spv_)[A-Za-z0-9_]*\b")),
    ("air_nir_call", re.compile(r"\b(?:nvmtl_|nullarc_)?air_nir[A-Za-z0-9_]*\s*\(")),
    ("nvmtl_vk_call", re.compile(r"\bnvmtl_vk_[A-Za-z0-9_]*\s*\(")),
    ("translator_call", re.compile(r"\b(?:nvmtl_translate|xlate_)[A-Za-z0-9_]*\s*\(")),
    ("radv_symbol", re.compile(r"\b(?:RADV|radv|radeon|Radeon|turnip|Turnip)[A-Za-z0-9_]*\b")),
    ("iokit_symbol", re.compile(r"\b(?:IOKit|IOConnect[A-Za-z0-9_]*|IOService[A-Za-z0-9_]*|IOMainPort[A-Za-z0-9_]*)\b")),
    ("metal_objc_symbol", re.compile(r"\b(?:objc_msgSend|MSG_[A-Za-z0-9_]+)\b")),
    ("metal_framework_include", re.compile(r'#\s*include\s*[<"](?:Metal|IOKit|vulkan|llvm|spirv)[^>"]*[>"]')),
    ("runtime_capture_call", re.compile(r"\bnvmtl_g2_runtime_(?!adapter)[A-Za-z0-9_]*\s*\(")),
    ("g1_runtime_call", re.compile(r"\bnvmtl_g1_runtime_[A-Za-z0-9_]*\s*\(")),
    ("runtime_loader_call", re.compile(r"\bnvmtl_air_nir_[A-Za-z0-9_]*\s*\(")),
)
FORBIDDEN_STRING_SUBSTRINGS = (
    "libvulkan", "libLLVM", "libnvmtl_translate", "air-opt", "libnullarc_air_nir",
    "/Volumes/", "/Users/",
)
FORBIDDEN_SYMBOL_RE = re.compile(
    r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|nvmtl_translate|xlate_|"
    r"air_nir|spv|SPIRV|dlopen|dlsym|posix_spawn|popen|system|getenv|"
    r"Metal|MTL|IOKit|IOConnect|IOService|nvmtl_g2_runtime_|nvmtl_g1_runtime_|"
    r"nvmtl_vk_|objc_msgSend"
)
FORBIDDEN_DEP_SUBSTRINGS = (
    "vulkan", "Vulkan", "LLVM", "llvm", "translate", "air_nir", "radeon", "Radeon",
    "turnip", "Turnip", "Metal", "MTL", "IOKit",
)
ADAPTER_ALLOWED_UNDEFINED = {
    "___bzero", "___stack_chk_fail", "___stack_chk_guard", "_memcpy", "_memset",
    "_memmove", "_strlen", "_strcmp", "_memcmp", "_snprintf", "_vsnprintf",
    # Checked stage 3A backend boundary entry point (defined in nvmtl_g2_backend_ops.c).
    "_nvmtl_g2_backend_build_and_commit",
}
ADAPTER_EXPECTED_DEFINED = {
    "_nvmtl_g2_adapter_status_name",
    "_nvmtl_g2_backend_ops_init_store",
    "_nvmtl_g2_commit_shape_copy",
    "_nvmtl_g2_committed_shape_init",
    "_nvmtl_g2_runtime_adapter_build_and_commit",
    "_nvmtl_g2_runtime_adapter_normalize",
}
FB_MAP_ALLOWED_UNDEFINED = {
    "___stack_chk_fail", "___stack_chk_guard", "_memcpy", "_memset",
    "_memmove", "_strlen", "_strcmp", "_memcmp", "_snprintf", "_vsnprintf",
}
FB_MAP_EXPECTED_DEFINED = {
    "_nvmtl_g2_shape_fb_map_status_name",
    "_nvmtl_g2_shape_fb_known_reject_mask",
    "_nvmtl_g2_shape_reject_to_fb",
}
FORBIDDEN_DEFINED = {
    "_nvmtl_g2_backend_submit_shape", "nvmtl_g2_backend_submit_shape",
}
RUNTIME_DIFF_SOURCES = (
    "src/nmplugin/nvmtl_native_render_g2_runtime.c",
    "src/nmplugin/nvmtl_native_render_g2.c",
    "src/nmplugin/nvmtl_pm4_gfx11_render_ext.c",
    "src/nmplugin/nvmtl_native_render_g1_runtime.c",
    "src/nmplugin/nvmtl_native_iosurface_vmidb.c",
    "src/nmplugin/nvmtl_native_render_g1_plan.c",
    "src/nmplugin/nvmtl_native_render_g1_exec.c",
    "src/nmplugin/nvmtl_air_nir_loader.c",
    "src/nmplugin/nvmtl_pm4_gfx11_render.c",
    "src/nmplugin/nvmtl_pm4_gfx11_tex.c",
    "src/nmplugin/nvmtl_pm4_compute.c",
    "src/nmplugin/nvmtl_native_async.c",
    "src/nmplugin/nvmtl_native_runtime.c",
)
DIFF_SOURCES = (
    "src/nmplugin/nvmtl_native_render_g2.c",
    "src/nmplugin/nvmtl_pm4_gfx11_render.c",
)


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def strip_c_comments_and_literals(text: str) -> tuple[str, list[str]]:
    """Mask C comments and string/char literal contents for code-token scans."""
    out: list[str] = []
    literals: list[str] = []
    i = 0
    n = len(text)
    state = "code"
    buf: list[str] = []
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if c == "/" and nxt == "/":
                out.append("  ")
                i += 2
                state = "line"
                continue
            if c == "/" and nxt == "*":
                out.append("  ")
                i += 2
                state = "block"
                continue
            if c == '"':
                out.append('""')
                i += 1
                state = "string"
                buf = []
                continue
            if c == "'":
                out.append("''")
                i += 1
                state = "char"
                buf = []
                continue
            out.append(c)
            i += 1
            continue
        if state == "line":
            if c == "\n":
                out.append("\n")
                state = "code"
            else:
                out.append(" ")
            i += 1
            continue
        if state == "block":
            if c == "*" and nxt == "/":
                out.append("  ")
                i += 2
                state = "code"
            else:
                out.append("\n" if c == "\n" else " ")
                i += 1
            continue
        if state == "string":
            if c == "\\" and i + 1 < n:
                buf.append(c)
                buf.append(nxt)
                i += 2
                continue
            if c == '"':
                literals.append("".join(buf))
                state = "code"
                i += 1
                continue
            buf.append(c)
            i += 1
            continue
        if state == "char":
            if c == "\\" and i + 1 < n:
                buf.append(c)
                buf.append(nxt)
                i += 2
                continue
            if c == "'":
                literals.append("".join(buf))
                state = "code"
                i += 1
                continue
            buf.append(c)
            i += 1
            continue
    return "".join(out), literals


def run(cmd: list[str], *, cwd: pathlib.Path = ROOT, env: dict[str, str] | None = None,
        timeout: int = 240) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, timeout=timeout)


def audit_sources(failures: list[str]) -> None:
    for rel in PROD_FILES:
        path = ROOT / rel
        if not path.is_file():
            failures.append(f"missing production file: {rel}")
            continue
        text = read(rel)
        if "SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0" not in text:
            failures.append(f"{rel}: missing PolyForm license header")
        includes = re.findall(r'^\s*#\s*include\s*([^/\n]+)', text, flags=re.MULTILINE)
        for inc in includes:
            inc = inc.strip()
            if inc not in ALLOWED_INCLUDES[path.name]:
                failures.append(f"{rel}: disallowed include {inc!r}")
        code, literals = strip_c_comments_and_literals(text)
        for label, pat in FORBIDDEN_CODE_PATTERNS:
            m = pat.search(code)
            if m:
                failures.append(f"{rel}: forbidden code token {label}: {m.group(0)!r}")
        joined = "\n".join(literals)
        for sub in FORBIDDEN_STRING_SUBSTRINGS:
            if sub in joined:
                failures.append(f"{rel}: forbidden string literal substring {sub!r}")
        for obsolete in ("nvmtl_g2_backend_submit_shape",):
            if obsolete in text:
                failures.append(f"{rel}: obsolete public handoff symbol {obsolete!r} present")

    # Isolated headers must stay free of runtime/backend/decoder includes in code.
    for rel in ("src/nmplugin/nvmtl_g2_pipeline_shape.h", "src/nmplugin/nvmtl_g2_backend_ops.h"):
        code, _ = strip_c_comments_and_literals(read(rel))
        for bad in ("nvmtl_native_render_g2", "nvmtl_native_render_g1", "nvmtl_pm4",
                    "nvmtl_air_nir", "nvmtl_vk", "nvmtl_g2_standalone_gate",
                    "Metal/", "IOKit/", "vulkan/", "nvmtl_air_decode"):
            if bad in code:
                failures.append(f"{rel}: isolated header references {bad!r}")

    # New adapter must stay isolated from the 303 decoder, 308 buffer lifetime,
    # and 305 probe files (only include its declared narrow set).
    adapter_text = read("src/nmplugin/nvmtl_g2_runtime_adapter.c") + read("src/nmplugin/nvmtl_g2_runtime_adapter.h")
    map_text = read("src/nmplugin/nvmtl_g2_shape_fb_map.c") + read("src/nmplugin/nvmtl_g2_shape_fb_map.h")
    for isolated in ("nvmtl_air_decode", "NVMTLObjects.h", "NVMTLDevice_contract.m",
                     "metal_realapp_scenekit_probe.m", "nvmtl_g2_standalone_gate"):
        if isolated in adapter_text:
            failures.append(f"adapter must stay isolated from {isolated!r}")
        if isolated in map_text:
            failures.append(f"shape->FB map must stay isolated from {isolated!r}")

    # Existing runtime/AIR/gate files must remain unwired from stage 3A/3B contracts, except the
    # single Item 315 stage 3C production consumer: nvmtl_native_render_g2_runtime.c. That wiring is
    # asserted positively below; every other production file stays unwired.
    runtime_wired = "nvmtl_native_render_g2_runtime.c"
    allowed_consumers = {pathlib.Path(p).name for p in PROD_FILES} | {runtime_wired}
    for p in sorted((ROOT / "src" / "nmplugin").iterdir()):
        if p.name in allowed_consumers or p.suffix not in (".c", ".h", ".m", ".mm"):
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        for tok in (
            "nvmtl_g2_pipeline_shape", "nvmtl_g2_backend_ops",
            "nvmtl_g2_backend_build_and_commit", "nvmtl_g2_metal_pipeline_desc",
            "nvmtl_g2_air_metadata", "nvmtl_g2_runtime_adapter",
            "nvmtl_g2_commit_shape_copy", "nvmtl_g2_backend_ops_init_store",
            "nvmtl_g2_shape_fb_map", "nvmtl_g2_shape_reject_to_fb",
            "nvmtl_g2_shape_fb_known_reject_mask", "NVMTL_G2_SHAPE_FB_CTX_",
            "NVMTL_G2_PIPELINE_SHAPE_ABI_VERSION", "NVMTL_G2_BACKEND_OPS_ABI_VERSION",
        ):
            if tok in text:
                failures.append(f"existing production file {p.name} references {tok} (outside the scoped stage 3C runtime consumer)")
        if p.name != "nvmtl_g2_standalone_gate.h":
            if "NVMTL_RENDER_G2_STANDALONE" in text or "nvmtl_g2_standalone_parse_gate" in text:
                failures.append(f"standalone gate unwired invariant violated by {p.name}")

    # Stage 3C production wiring: the runtime alone consumes the adapter and contextual shape->FB map
    # with fresh committed shape construction and the emitter-domain reject mapper kept separate.
    rt_c_wired = read("src/nmplugin/nvmtl_native_render_g2_runtime.c")
    for tok in (
        '#include "nvmtl_g2_runtime_adapter.h"',
        '#include "nvmtl_g2_shape_fb_map.h"',
        "nvmtl_g2_committed_shape_init(",
        "g2_rt_commit_shape_for_draw(",
        "nvmtl_g2_runtime_adapter_build_and_commit(",
        "nvmtl_g2_shape_reject_to_fb(",
        "g2_rt_committed_shape_usable(",
        "g2_rt_shape_depth_state(",
        "g2_rt_shape_raster_state(",
        "g2_rt_shape_blend_state(",
        "g2_rt_emitter_reject_bits_to_fb(",
    ):
        if tok not in rt_c_wired:
            failures.append(f"stage 3C runtime wiring missing token: {tok!r}")
    for forbidden_direct in ("nvmtl_g2_pipeline_shape_build(", "nvmtl_g2_backend_build_and_commit(",
                             "g2_rt_reject_bits_to_fb("):
        if forbidden_direct in rt_c_wired:
            failures.append(f"stage 3C runtime must not call {forbidden_direct!r} directly")
    build_sh = read("src/nmplugin/build.sh")
    makefile_wired = read("Makefile")
    for unit in ("nvmtl_g2_pipeline_shape", "nvmtl_g2_backend_ops",
                 "nvmtl_g2_runtime_adapter", "nvmtl_g2_shape_fb_map"):
        if f"{unit}.c" not in makefile_wired or f"{unit}.o" not in build_sh:
            failures.append(f"stage 3C plugin/test build wiring missing {unit}")

    # Default compatibility path anchors and frozen invariants remain intact.
    tables = read("src/phxbringup/v2/PhxV2Tables.h")
    m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
    if not m or m.group(1) != "36":
        failures.append("kKextBuild must remain 36")
    rt_h = read("src/nmplugin/nvmtl_native_render_g2_runtime.h")
    rt_c = read("src/nmplugin/nvmtl_native_render_g2_runtime.c")
    if "NVMTL_G2_FB_REASON_COUNT = 13" not in rt_h:
        failures.append("G2 fallback bucket count changed (must stay 13)")
    if "NVMTL_G2_CAP_DIAG_COUNT                        37u" not in rt_h:
        failures.append("capture diagnostic bit count changed (must stay 37)")
    for tok in (
        "resolve action requires 4x MSAA source",
        "wants_resolve ? NVMTL_G2_FB_UNSUPPORTED_RESOLVE : NVMTL_G2_FB_UNSUPPORTED_MSAA",
    ):
        if tok not in rt_c:
            failures.append(f"4x MSAA fail-closed invariant missing: {tok!r}")
    vk_c = read("src/nmplugin/nvmtl_vk.c")
    if "libvulkan_radeon.dylib" not in vk_c:
        failures.append("default RADV loader anchor missing")
    optin_m = read("src/nmplugin/NVMTLLibraryLoad.m")
    if "NVMTL_RENDER_G2_STANDALONE" in optin_m:
        failures.append("NVMTLLibraryLoad.m must not auto-enable the standalone gate")

    # Build/CI wiring for this focused suite (standalone runner is also kept).
    makefile = read("Makefile")
    for tok in ("test-item309-g2-stage3b",
                "python3 -B tests/test_item309_g2_stage3b.py"):
        if tok not in makefile:
            failures.append(f"Makefile missing Item 309 token: {tok!r}")
    if "test-item309-g2-stage3b" not in makefile.split("check-wave18c:", 1)[1].split("\n", 1)[0]:
        failures.append("check-wave18c does not include test-item309-g2-stage3b")
    ci = read("tools/nullarc_offline_ci.py")
    if "item309-g2-stage3b" not in ci:
        failures.append("offline CI catalog missing item309-g2-stage3b suite")
    audit_tool = read("tools/audit_native_g2_dependencies.py")
    for tok in ("src/nmplugin/nvmtl_g2_runtime_adapter.c",
                "src/nmplugin/nvmtl_g2_runtime_adapter.h",
                "src/nmplugin/nvmtl_g2_shape_fb_map.c",
                "src/nmplugin/nvmtl_g2_shape_fb_map.h"):
        if tok not in audit_tool:
            failures.append(f"dependency audit tool missing source {tok!r}")
    for rel, lic in ((TEST_ADAPTER, "SPDX-License-Identifier: MIT"),
                     (TEST_DIFF, "SPDX-License-Identifier: MIT"),
                     (TEST_RTDIFF, "SPDX-License-Identifier: MIT"),
                     (TEST_FB, "SPDX-License-Identifier: MIT"),
                     (RUNNER, "SPDX-License-Identifier: MIT"),
                     (DOC, "Item 309"),
                     (DOC_FB, "Item 309")):
        path = ROOT / rel
        if not path.is_file():
            failures.append(f"missing item file: {rel}")
        elif lic not in read(rel):
            failures.append(f"{rel}: missing required token/license {lic!r}")

    if (ROOT / DOC).is_file():
        doc = read(DOC)
        for tok in (
            "Item 309", "stage 3B", "nvmtl_g2_runtime_adapter",
            "nvmtl_g2_backend_build_and_commit", "nvmtl_g2_pipeline_shape",
            "nvmtl_g2_runtime_pipeline", "nvmtl_g1_runtime_compiled_shader",
            "missing metadata", "4x MSAA", "zero callback", "unwired",
            "default-OFF", "standalone", "no runtime independence",
            "differential parity", "Files changed", "Verification", "Gaps",
        ):
            if tok not in doc:
                failures.append(f"{DOC} missing required token: {tok!r}")
        for forbidden in ("runtime independence achieved", "GPU-verified", "hardware-verified"):
            if forbidden in doc:
                failures.append(f"{DOC} must not claim: {forbidden!r}")

    if (ROOT / DOC_FB).is_file():
        docfb = read(DOC_FB)
        for tok in (
            "Item 309", "shape.reject_mask", "NVMTL_G2_FB_", "0x400", "0x800",
            "NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED", "NVMTL_G2_SHAPE_REJECT_RESOLVE",
            "sample_count", "color_resolve_mask", "missing context",
            "unknown", "fail closed", "unwired", "default-OFF",
            "differential", "Files changed", "Verification", "Gaps",
        ):
            if tok not in docfb:
                failures.append(f"{DOC_FB} missing required token: {tok!r}")
        for forbidden in ("runtime independence achieved", "GPU-verified",
                          "hardware-verified", "draw activation enabled"):
            if forbidden in docfb:
                failures.append(f"{DOC_FB} must not claim: {forbidden!r}")


def audit_adapter_symbols(compiler: str, tmp: pathlib.Path, failures: list[str]) -> None:
    obj = tmp / "nvmtl_g2_runtime_adapter.o"
    r = run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
             "-Isrc/nmplugin", "-c", "src/nmplugin/nvmtl_g2_runtime_adapter.c",
             "-o", str(obj)])
    if r.returncode != 0:
        failures.append(f"adapter object compile failed: {r.stderr.strip()}")
        return
    r = run(["nm", "-u", str(obj)])
    if r.returncode != 0:
        failures.append(f"nm -u failed for adapter: {r.stderr.strip()}")
        return
    undef = {tok for line in r.stdout.splitlines() for tok in line.split() if tok.startswith("_")}
    if not undef:
        failures.append("adapter object nm -u returned no symbols")
    for sym in sorted(undef):
        if FORBIDDEN_SYMBOL_RE.search(sym):
            failures.append(f"adapter object forbidden undefined symbol {sym}")
        if sym not in ADAPTER_ALLOWED_UNDEFINED:
            failures.append(f"adapter object unexpected undefined symbol {sym} (not libc/backend boundary)")
    r = run(["nm", "-g", str(obj)])
    if r.returncode != 0:
        failures.append(f"nm -g failed for adapter: {r.stderr.strip()}")
    else:
        defined = {tok for line in r.stdout.splitlines() for tok in line.split()
                   if tok.startswith("_") and not line.strip().startswith("U ")}
        for obsolete in FORBIDDEN_DEFINED:
            if obsolete in defined:
                failures.append(f"adapter object exposes obsolete handoff symbol {obsolete}")
        missing = ADAPTER_EXPECTED_DEFINED - defined
        if missing:
            failures.append(f"adapter object missing expected defined symbols: {sorted(missing)}")
        extra = defined - ADAPTER_EXPECTED_DEFINED
        if extra:
            failures.append(f"adapter object has unexpected global symbols: {sorted(extra)}")
    r = run(["otool", "-L", str(obj)])
    if r.returncode == 0:
        for line in r.stdout.splitlines()[1:]:
            for sub in FORBIDDEN_DEP_SUBSTRINGS:
                if sub in line:
                    failures.append(f"adapter object forbidden dependency {line.strip()!r}")


def audit_fb_map_symbols(compiler: str, tmp: pathlib.Path, failures: list[str]) -> None:
    obj = tmp / "nvmtl_g2_shape_fb_map.o"
    r = run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
             "-Isrc/nmplugin", "-c", "src/nmplugin/nvmtl_g2_shape_fb_map.c",
             "-o", str(obj)])
    if r.returncode != 0:
        failures.append(f"shape->FB map object compile failed: {r.stderr.strip()}")
        return
    r = run(["nm", "-u", str(obj)])
    if r.returncode != 0:
        failures.append(f"nm -u failed for shape->FB map: {r.stderr.strip()}")
        return
    undef = {tok for line in r.stdout.splitlines() for tok in line.split() if tok.startswith("_")}
    if not undef:
        failures.append("shape->FB map object nm -u returned no symbols")
    for sym in sorted(undef):
        if FORBIDDEN_SYMBOL_RE.search(sym):
            failures.append(f"shape->FB map object forbidden undefined symbol {sym}")
        if sym not in FB_MAP_ALLOWED_UNDEFINED:
            failures.append(f"shape->FB map object unexpected undefined symbol {sym}")
    r = run(["nm", "-g", str(obj)])
    if r.returncode != 0:
        failures.append(f"nm -g failed for shape->FB map: {r.stderr.strip()}")
    else:
        defined = {tok for line in r.stdout.splitlines() for tok in line.split()
                   if tok.startswith("_") and not line.strip().startswith("U ")}
        missing = FB_MAP_EXPECTED_DEFINED - defined
        if missing:
            failures.append(f"shape->FB map missing expected defined symbols: {sorted(missing)}")
        extra = defined - FB_MAP_EXPECTED_DEFINED
        if extra:
            failures.append(f"shape->FB map unexpected global symbols: {sorted(extra)}")
    r = run(["otool", "-L", str(obj)])
    if r.returncode == 0:
        for line in r.stdout.splitlines()[1:]:
            for sub in FORBIDDEN_DEP_SUBSTRINGS:
                if sub in line:
                    failures.append(f"shape->FB map object forbidden dependency {line.strip()!r}")


def check_binary_deps(binary: pathlib.Path, failures: list[str], label: str) -> None:
    r = run(["otool", "-L", str(binary)])
    if r.returncode != 0:
        failures.append(f"{label}: otool -L failed: {r.stderr.strip()}")
        return
    for line in r.stdout.splitlines()[1:]:
        path = line.strip().split(" ", 1)[0]
        if not path:
            continue
        if path.startswith("/usr/lib/") or "libclang_rt." in path:
            for sub in FORBIDDEN_DEP_SUBSTRINGS:
                if sub in path:
                    failures.append(f"{label}: forbidden linked dependency {path}")
            continue
        failures.append(f"{label}: unexpected non-system linked dependency {path}")


def compile_and_run(compiler: str, tmp: pathlib.Path, failures: list[str]) -> list[str]:
    summaries: list[str] = []
    base = [
        compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-Isrc/nmplugin",
    ]
    stage3a = ["src/nmplugin/nvmtl_g2_pipeline_shape.c", "src/nmplugin/nvmtl_g2_backend_ops.c"]
    adapter = ["src/nmplugin/nvmtl_g2_runtime_adapter.c"]
    fbmap = ["src/nmplugin/nvmtl_g2_shape_fb_map.c"]
    env = {"PATH": "/usr/bin:/bin:/usr/sbin:/sbin", "HOME": "/tmp",
           "ASAN_OPTIONS": "detect_leaks=0"}

    cases = (
        ("adapter", tmp / "test_item309_adapter",
         [TEST_ADAPTER] + stage3a + adapter, [], r"Item309 stage 3B adapter: (\d+) checks, 0 failures", 1000),
        ("differential", tmp / "test_item309_diff",
         [TEST_DIFF] + stage3a + adapter + list(DIFF_SOURCES), ["-lm"],
         r"Item309 stage 3B differential: (\d+) checks, 0 failures", 250),
        ("runtime-differential", tmp / "test_item309_rtdiff",
         [TEST_RTDIFF] + stage3a + adapter + fbmap + list(RUNTIME_DIFF_SOURCES), ["-lm"],
         r"Item309 stage 3B runtime differential: (\d+) checks, 0 failures", 120),
        ("shape-fb-map", tmp / "test_item309_fb_map",
         [TEST_FB] + fbmap, [],
         r"Item309 G2 shape->FB map: (\d+) checks, 0 failures", 1000),
    )
    for label, binary, sources, extra, pattern, min_checks in cases:
        cmd = base + sources + extra + ["-o", str(binary)]
        r = run(cmd)
        if r.returncode != 0:
            failures.append(f"{label} C test compile failed:\n{r.stderr.strip()}")
            continue
        rr = run([str(binary)], env=env)
        if rr.returncode != 0:
            failures.append(f"{label} C test failed rc={rr.returncode}:\n{rr.stdout.strip()}\n{rr.stderr.strip()}")
            continue
        m = re.search(pattern, rr.stdout)
        if not m:
            failures.append(f"{label} C test summary missing/failed: {rr.stdout.strip()!r}")
            continue
        checks = int(m.group(1))
        if checks < min_checks:
            failures.append(f"{label} C test check count unexpectedly low: {checks}")
        summaries.append(rr.stdout.strip())
        check_binary_deps(binary, failures, f"{label} test binary")
        rn = run(["nm", "-u", str(binary)])
        if rn.returncode == 0:
            # The runtime-differential binary intentionally links the existing runtime
            # loader/log TUs (default path) for parity; only its pre-existing dlopen/
            # dlsym/getenv imports are exempt. No LLVM/Vulkan/RADV/translator/Metal/IOKit
            # symbol is permitted, and the adapter/differential binaries stay strict.
            rt_exempt = {"_dlopen", "_dlsym", "_getenv"} if label == "runtime-differential" else set()
            for line in rn.stdout.splitlines():
                for tok in line.split():
                    if not tok.startswith("_"):
                        continue
                    if tok in rt_exempt:
                        continue
                    if FORBIDDEN_SYMBOL_RE.search(tok):
                        failures.append(f"{label} test binary: forbidden undefined symbol {tok}")
    return summaries


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cc", default=os.environ.get("CC", ""), help="C compiler (default: clang, then cc)")
    ap.add_argument("--keep-temp", action="store_true")
    args = ap.parse_args()

    failures: list[str] = []
    compiler = args.cc or shutil.which("clang") or shutil.which("cc") or ""
    if not compiler:
        print("FAIL: no clang/cc compiler found", file=sys.stderr)
        return 1

    for rel in PROD_FILES + (TEST_ADAPTER, TEST_DIFF, TEST_RTDIFF, TEST_FB, RUNNER, DOC, DOC_FB):
        if not (ROOT / rel).is_file():
            failures.append(f"missing file: {rel}")
    if not failures:
        audit_sources(failures)

    tmp = pathlib.Path(tempfile.mkdtemp(prefix="nullarc-item309-stage3b-"))
    summaries: list[str] = []
    try:
        audit_adapter_symbols(compiler, tmp, failures)
        audit_fb_map_symbols(compiler, tmp, failures)
        summaries = compile_and_run(compiler, tmp, failures)
    finally:
        if args.keep_temp:
            print(f"kept build directory: {tmp}")
        else:
            shutil.rmtree(tmp, ignore_errors=True)

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"Item 309 stage 3B: {len(failures)} failure(s)", file=sys.stderr)
        return 1
    print(f"Item 309 stage 3B: OK ({'; '.join(summaries)}); "
          "source/symbol/dependency audit clean, adapter isolated; stage 3C runtime-wired, default-OFF/standalone unchanged")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
