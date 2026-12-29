#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 301 PR1 / Item 302 stage 1: CPU-only native render G2 dependency audit.

Source-only by default (no filesystem scan outside the repository, no GPU, no
IOKit, no live-state read/write). It does three things:

  1. Reports the known, currently allowed RADV / translator / libLLVM cold-decode
     edges with exact repository-relative source anchors (fails if an anchor moves).
  2. Audits the candidate standalone G2 translation units (emitter, runtime,
     native transport/scheduler/device/allocator primitives and the standalone
     grant) for direct-link/loader/Vulkan/LLVM/IOKit leakage in code tokens and
     runtime path strings.
  3. Audits the build recipes (compiler dylib `AMD_LLVM_AVAILABLE=0`, no direct
     `-lvulkan` / `-lLLVM` link flags) and optionally inspects explicitly passed
     `otool -L` / `nm -u` artifact outputs.

Usage:
  python3 -B tools/audit_native_g2_dependencies.py [--format text|json]
  python3 -B tools/audit_native_g2_dependencies.py --artifact dylib=build/libnullarc_air_nir.dylib
  python3 -B tools/audit_native_g2_dependencies.py --self-test

Exit code 0 means no audit violations; 1 means at least one violation or a
missing expected dependency anchor. No runtime behavior is changed.
"""
from __future__ import annotations

import argparse
import dataclasses
import json
import pathlib
import re
import subprocess
import sys
from typing import Dict, Iterable, List, Sequence, Tuple

SCHEMA = "nullarc-native-g2-dependency-audit/1"
ROOT = pathlib.Path(__file__).resolve().parents[1]

# Candidate standalone G2 core translators. Every entry is analyzed with comments
# and string-literal contents masked for code-token scans, plus a separate string
# literal scan for forbidden runtime library paths.
# (repository-relative path, claims zero IOKit dependency)
STANDALONE_CORE_FILES: Tuple[Tuple[str, bool], ...] = (
    ("src/nmplugin/nvmtl_native_render_g2.c", True),
    ("src/nmplugin/nvmtl_native_render_g2_runtime.c", True),
    ("src/nmplugin/nvmtl_native_async.c", True),
    ("src/nmplugin/nvmtl_native_device.c", True),
    ("src/nmplugin/nvmtl_native_cmdsched.c", True),
    ("src/nmplugin/nvmtl_native_core_runtime.c", True),
    ("src/nmplugin/nvmtl_native_isa_cache.c", True),
    ("src/nmplugin/nvmtl_native_scratch.c", True),
    ("src/nmplugin/nvmtl_native_heap.c", True),
    ("src/nmplugin/nvmtl_native_sync.c", True),
    ("src/nmplugin/nvmtl_native_metal_bus.c", True),
    # The pure-C Phx transport deliberately owns the system IOKit connection path.
    ("src/nmplugin/nvmtl_native_phx_transport.c", False),
    ("src/nmplugin/nvmtl_g2_standalone_gate.h", True),
    ("src/nmplugin/nvmtl_air_decode.c", True),
    ("src/nmplugin/nvmtl_air_decode.h", True),
    # Item 317 standalone cold/warm AIR byte-to-text gateway (isolated ABI;
    # consumes the decoder and established NVC1/atomic cache helpers only).
    ("src/nmplugin/nvmtl_air_gateway.c", True),
    ("src/nmplugin/nvmtl_air_gateway.h", True),
    # Item 318 strict production loader entry used by NVMTLLibraryLoad.m
    # (pure-C gateway consumer; no LLVM/dlopen/subprocess/IOKit/env calls).
    ("src/nmplugin/nvmtl_air_loader_strict.c", True),
    ("src/nmplugin/nvmtl_air_loader_strict.h", True),
    # Item 318 strict production compile adapter (gateway text -> existing
    # native AIR->NIR->ACO compiler interface; no translator/LLVM fallback).
    ("src/nmplugin/nvmtl_air_strict_compile.c", True),
    ("src/nmplugin/nvmtl_air_strict_compile.h", True),
    # Item 323 strict native NVSC compute pipeline validation + offline capture
    # over the existing pure-C native dispatch preparation interfaces.
    ("src/nmplugin/nvmtl_air_compute_capture.c", True),
    ("src/nmplugin/nvmtl_air_compute_capture.h", True),
    # Item 325 strict native NVSC constant VS/PS render pipeline validation +
    # offline pre-submission capture through the pure-C G1 render package gate.
    ("src/nmplugin/nvmtl_air_render_capture.c", True),
    ("src/nmplugin/nvmtl_air_render_capture.h", True),
    ("src/nmplugin/nvmtl_air_nvsc.h", True),
    # Item 309 stage 3B pure-C producer adapter: consumes captured runtime/AIR
    # producer structs only; no Vulkan/LLVM/translator/IOKit/loader calls.
    ("src/nmplugin/nvmtl_g2_runtime_adapter.c", True),
    ("src/nmplugin/nvmtl_g2_runtime_adapter.h", True),
    # Item 309 follow-up pure-C shape reject -> legacy NVMTL_G2_FB_* mapper.
    ("src/nmplugin/nvmtl_g2_shape_fb_map.c", True),
    ("src/nmplugin/nvmtl_g2_shape_fb_map.h", True),
    # Item 304 stage 3A pure-C pipeline-shape contracts + checked backend ops.
    ("src/nmplugin/nvmtl_g2_pipeline_shape.c", True),
    ("src/nmplugin/nvmtl_g2_pipeline_shape.h", True),
    ("src/nmplugin/nvmtl_g2_backend_ops.c", True),
    ("src/nmplugin/nvmtl_g2_backend_ops.h", True),
)

# Known allowed dependencies of the current default path. Each anchor must exist.
KNOWN_DEPENDENCIES: Dict[str, Tuple[Tuple[str, str], ...]] = {
    "radv_vulkan_runtime": (
        ("src/nmplugin/nvmtl_vk.c", "libvulkan_radeon.dylib"),
        ("src/nmplugin/nvmtl_vk.c", "dlopen(NVMTL_ICD_LIB"),
    ),
    "vulkan_header_include_only": (
        ("src/nmplugin/nvmtl_vk_abi_consts.h", "#include <vulkan/vulkan_core.h>"),
        ("src/nmplugin/build_legacy.sh", '-I"$VK"'),
    ),
    "translator_shared_lib": (
        ("src/nmplugin/NVMTLLibraryLoad.m", "libnvmtl_translate.dylib"),
    ),
    "llvm_cold_air_decode": (
        ("src/nmplugin/NVMTLLibraryLoad.m", "air-runtime/libLLVM.dylib"),
        ("src/nmplugin/NVMTLLibraryLoad.m", "LLVMParseBitcodeInContext2"),
        ("src/nmplugin/NVMTLLibraryLoad.m", "NVMTL_AIR_OPT"),
    ),
    "g2_compiler_dylib": (
        ("src/nmplugin/nvmtl_air_nir_loader.c", "dlopen(path, RTLD_NOW | RTLD_LOCAL)"),
        ("src/nmplugin/nvmtl_air_nir_loader.h",
         'NVMTL_AIR_NIR_DEFAULT_DYLIB'),
        ("src/nmplugin/nvmtl_air_nir_loader.h",
         'CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libnullarc_air_nir.dylib'),
        ("tools/stage3_air_nir_poc/build_dylib.sh", "-DAMD_LLVM_AVAILABLE=0"),
    ),
    "release_packaging": (
        ("tools/release/build_release.sh", "libvulkan_radeon.dylib"),
        ("tools/release/build_release.sh", "libnullarc_air_nir.dylib"),
    ),
}

# Code-token rules applied after C comments and string literal contents are masked.
FORBIDDEN_CODE_PATTERNS: Tuple[Tuple[str, re.Pattern[str]], ...] = (
    ("dlopen", re.compile(r"\bdlopen\s*\(")),
    ("dlsym", re.compile(r"\bdlsym\s*\(")),
    ("posix_spawn", re.compile(r"\bposix_spawn[A-Za-z0-9_]*\s*\(")),
    ("popen_or_system", re.compile(r"\b(?:popen|system)\s*\(")),
    ("vulkan_include", re.compile(r'#\s*include\s*[<"]vulkan(?:/[^>"]*)?[>"]')),
    ("llvm_include", re.compile(r'#\s*include\s*[<"]llvm(?:/[^>"]*)?[>"]')),
    ("nvmtl_vk_call", re.compile(r"\bnvmtl_vk_[A-Za-z0-9_]+\s*\(")),
    ("vk_call", re.compile(r"\bvk[A-Z][A-Za-z0-9_]*\s*\(")),
    ("llvm_call", re.compile(r"\bLLVM[A-Za-z0-9_]*\s*\(")),
)

IOKIT_CODE_PATTERNS: Tuple[Tuple[str, re.Pattern[str]], ...] = (
    ("iokit_include", re.compile(r'#\s*include\s*[<"]IOKit/')),
    ("ioconnect_call", re.compile(r"\bIOConnect[A-Za-z0-9_]*\s*\(")),
    ("ioservice_call", re.compile(r"\bIOService[A-Za-z0-9_]*\s*\(")),
    ("iomainport_call", re.compile(r"\bIOMainPort[A-Za-z0-9_]*\s*\(")),
)

FORBIDDEN_STRING_SUBSTRINGS: Tuple[str, ...] = (
    "libvulkan",
    "libLLVM",
    "air-runtime/libLLVM",
    "air-opt",
    "libnvmtl_translate",
)

GATE_FILE = "src/nmplugin/nvmtl_g2_standalone_gate.h"
GATE_REQUIRED_TOKENS: Tuple[str, ...] = (
    "NVMTL_G2_ENV_STANDALONE",
    '"NVMTL_RENDER_G2_STANDALONE"',
    "nvmtl_g2_standalone_parse_gate",
    "nvmtl_g2_standalone_exact_one",
    "nvmtl_g2_runtime_parse_gate",
    "nvmtl_native_optin_critical_process",
    'value[0] == \'1\' && value[1] == \'\\0\'',
)
GATE_FORBIDDEN_PATTERNS: Tuple[Tuple[str, re.Pattern[str]], ...] = (
    ("getenv", re.compile(r"\bgetenv\s*\(")),
    ("setenv", re.compile(r"\bsetenv\s*\(")),
    ("unsetenv", re.compile(r"\bunsetenv\s*\(")),
)

BUILD_RECIPE_FORBIDDEN_LINK_FLAGS: Tuple[Tuple[str, re.Pattern[str]], ...] = (
    ("direct_llvm_link", re.compile(r"(?:^|\s)-lLLVM\b")),
    ("direct_vulkan_link", re.compile(r"(?:^|\s)-lvulkan(?:[A-Za-z0-9_]*)?\b")),
)

SYSTEM_DEP_PREFIXES: Tuple[str, ...] = (
    "/usr/lib/",
    "/System/Library/Frameworks/",
    "/System/Library/PrivateFrameworks/",
)
DEP_LINE_RE = re.compile(r"^\s+(\S+)\s+\(compatibility version")
SYMBOL_LINE_RE = re.compile(r"^\s*(?:U\s+|[0-9A-Fa-f]{4,16}\s+[A-Za-z]\s+)?(_[A-Za-z0-9_$.@]+)\s*$")
FORBIDDEN_SYMBOL_RE = re.compile(
    r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|nvmtl_translate|xlate_"
)
FORBIDDEN_DEP_SUBSTRINGS = ("libvulkan", "libLLVM", "libnvmtl_translate", "air-opt")


@dataclasses.dataclass
class Violation:
    scope: str
    detail: str

    def as_dict(self) -> Dict[str, str]:
        return {"scope": self.scope, "detail": self.detail}


def _read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def strip_c_comments(text: str) -> str:
    """Replace C/C++ comments with spaces while preserving newlines and literals."""
    out: List[str] = []
    i = 0
    n = len(text)
    state = "code"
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
            out.append(c)
            if c == '"':
                state = "string"
            elif c == "'":
                state = "char"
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
        # string or char literal: keep delimiters, escapes, and newlines
        out.append(c)
        if c == "\\" and i + 1 < n:
            out.append(text[i + 1])
            i += 2
            continue
        if (state == "string" and c == '"') or (state == "char" and c == "'"):
            state = "code"
        i += 1
    return "".join(out)


def mask_c_literals(comment_free: str) -> str:
    """Blank the contents of string/char literals (preserving newlines) for token scans."""
    out: List[str] = []
    i = 0
    n = len(comment_free)
    state = "code"
    while i < n:
        c = comment_free[i]
        if state == "code":
            if c == '"':
                out.append('"')
                state = "string"
            elif c == "'":
                out.append("'")
                state = "char"
            else:
                out.append(c)
            i += 1
            continue
        if state == "string" and c == '"':
            out.append('"')
            state = "code"
            i += 1
            continue
        if state == "char" and c == "'":
            out.append("'")
            state = "code"
            i += 1
            continue
        if c == "\\" and i + 1 < n:
            out.append("  ")
            i += 2
            continue
        out.append("\n" if c == "\n" else " ")
        i += 1
    return "".join(out)


def extract_c_string_literals(comment_free: str) -> List[str]:
    """Return raw string literal contents (comments already stripped)."""
    values: List[str] = []
    i = 0
    n = len(comment_free)
    while i < n:
        if comment_free[i] != '"':
            i += 1
            continue
        i += 1
        buf: List[str] = []
        while i < n:
            c = comment_free[i]
            if c == "\\" and i + 1 < n:
                buf.append(comment_free[i + 1])
                i += 2
                continue
            if c == '"':
                i += 1
                break
            buf.append(c)
            i += 1
        values.append("".join(buf))
    return values


def _line_number(text: str, pos: int) -> int:
    return text.count("\n", 0, pos) + 1


def _find_pattern_hits(code_text: str, patterns: Sequence[Tuple[str, re.Pattern[str]]]) -> List[Dict[str, object]]:
    hits: List[Dict[str, object]] = []
    for label, rx in patterns:
        for m in rx.finditer(code_text):
            hits.append({"rule": label, "line": _line_number(code_text, m.start()), "match": m.group(0)})
    return hits


def audit_source() -> Dict[str, object]:
    violations: List[Violation] = []

    # --- 1. Known dependency anchors (current default path) ---
    known: Dict[str, List[Dict[str, object]]] = {}
    for label, anchors in KNOWN_DEPENDENCIES.items():
        rows: List[Dict[str, object]] = []
        for rel, needle in anchors:
            path = ROOT / rel
            if not path.is_file():
                violations.append(Violation("known_dependency", f"{label}: missing file {rel}"))
                continue
            text = path.read_text(encoding="utf-8")
            pos = text.find(needle)
            if pos < 0:
                violations.append(
                    Violation("known_dependency", f"{label}: anchor {needle!r} missing from {rel}")
                )
                continue
            rows.append({"file": rel, "line": _line_number(text, pos), "token": needle})
        known[label] = rows

    # --- 2. Candidate standalone G2 core TUs ---
    core: Dict[str, Dict[str, object]] = {}
    for rel, zero_iokit in STANDALONE_CORE_FILES:
        path = ROOT / rel
        if not path.is_file():
            violations.append(Violation("standalone_core", f"missing file {rel}"))
            core[rel] = {"ok": False, "zero_iokit": zero_iokit, "errors": ["missing file"]}
            continue
        raw = path.read_text(encoding="utf-8")
        comment_free = strip_c_comments(raw)
        code = mask_c_literals(comment_free)
        hits = _find_pattern_hits(code, FORBIDDEN_CODE_PATTERNS)
        if zero_iokit:
            hits.extend(_find_pattern_hits(code, IOKIT_CODE_PATTERNS))
        string_hits: List[Dict[str, object]] = []
        for literal in extract_c_string_literals(comment_free):
            for needle in FORBIDDEN_STRING_SUBSTRINGS:
                if needle in literal:
                    string_hits.append({"rule": "forbidden_string_literal", "needle": needle})
        errors = [f"{h['rule']} at line {h['line']}" for h in hits]
        errors.extend(f"forbidden string literal containing {h['needle']!r}" for h in string_hits)
        for err in errors:
            violations.append(Violation("standalone_core", f"{rel}: {err}"))
        core[rel] = {
            "ok": not errors,
            "zero_iokit": zero_iokit,
            "code_hits": hits,
            "string_hits": string_hits,
        }

    # --- 3. Standalone gate header contract (pure parser, no env reads) ---
    gate_path = ROOT / GATE_FILE
    gate_errors: List[str] = []
    if not gate_path.is_file():
        gate_errors.append("missing gate header")
    else:
        gate_raw = gate_path.read_text(encoding="utf-8")
        gate_comment_free = strip_c_comments(gate_raw)
        gate_code = mask_c_literals(gate_comment_free)
        for needle in GATE_REQUIRED_TOKENS:
            if needle not in gate_raw:
                gate_errors.append(f"missing required token {needle!r}")
        for hit in _find_pattern_hits(gate_code, GATE_FORBIDDEN_PATTERNS):
            gate_errors.append(f"{hit['rule']} at line {hit['line']}")
        for hit in _find_pattern_hits(gate_code, FORBIDDEN_CODE_PATTERNS):
            gate_errors.append(f"{hit['rule']} at line {hit['line']}")
    for err in gate_errors:
        violations.append(Violation("standalone_gate", f"{GATE_FILE}: {err}"))

    # --- 4. Build recipes ---
    recipes: Dict[str, Dict[str, object]] = {}
    dylib_recipe = "tools/stage3_air_nir_poc/build_dylib.sh"
    driver_recipe = "src/nmplugin/build.sh"
    if (ROOT / dylib_recipe).is_file():
        raw = _read(dylib_recipe)
        non_comment = [ln for ln in raw.splitlines() if not ln.lstrip().startswith("#")]
        dylib_ok = any("-DAMD_LLVM_AVAILABLE=0" in ln for ln in non_comment)
        if not dylib_ok:
            violations.append(Violation("build_recipe", f"{dylib_recipe}: -DAMD_LLVM_AVAILABLE=0 missing"))
        for label, rx in BUILD_RECIPE_FORBIDDEN_LINK_FLAGS:
            for ln in non_comment:
                if rx.search(ln):
                    violations.append(Violation("build_recipe", f"{dylib_recipe}: {label} in {ln.strip()!r}"))
        recipes[dylib_recipe] = {"ok": dylib_ok}
    else:
        violations.append(Violation("build_recipe", f"{dylib_recipe}: missing file"))

    if (ROOT / driver_recipe).is_file():
        raw = _read(driver_recipe)
        non_comment = [ln for ln in raw.splitlines() if not ln.lstrip().startswith("#")]
        driver_ok = True
        for label, rx in BUILD_RECIPE_FORBIDDEN_LINK_FLAGS:
            for ln in non_comment:
                if rx.search(ln):
                    violations.append(Violation("build_recipe", f"{driver_recipe}: {label} in {ln.strip()!r}"))
                    driver_ok = False
        recipes[driver_recipe] = {"ok": driver_ok}
    else:
        violations.append(Violation("build_recipe", f"{driver_recipe}: missing file"))

    for rel in ("src/nmplugin/build.sh", "tools/item328_native_standalone/build_strict.sh"):
        if (ROOT / rel).is_file():
            raw = _read(rel)
            for forbidden in ("VULKAN_HEADERS", "Vulkan-Headers", '-I"$VK"'):
                if forbidden in raw:
                    violations.append(Violation("build_recipe", f"{rel}: forbidden Vulkan build input {forbidden!r}"))
    umbrella = _read("src/nmplugin/NVMTLDevice.m")
    if "#include <vulkan/" in umbrella:
        violations.append(Violation("build_recipe", "NVMTLDevice.m contains a direct Vulkan header include"))
    standalone_macro = "NVMTL_NATIVE_" + "STANDALONE"
    expected_switch = (
        f"#if defined({standalone_macro}) && {standalone_macro}\n"
        '#include \"nvmtl_vk_standalone.c\"\n'
        '#include \"nvmtl_native_vk_runtime.c\"\n'
        "#else\n"
        '#include \"nvmtl_vk.c\"\n'
        "#endif"
    )
    if expected_switch not in umbrella:
        violations.append(Violation("build_recipe", "NVMTLDevice.m is missing the exact guarded standalone/legacy backend switch"))
    legacy_includes = [m.start() for m in re.finditer(r'^\s*#include\s+[<\"]nvmtl_vk\.c[>\"]', umbrella, re.MULTILINE)]
    switch_pos = umbrella.find(expected_switch)
    if switch_pos < 0 or len(legacy_includes) != 1 or not (switch_pos <= legacy_includes[0] < switch_pos + len(expected_switch)):
        violations.append(Violation("build_recipe", "NVMTLDevice.m includes nvmtl_vk.c outside the guarded legacy branch"))

    return {
        "schema": SCHEMA,
        "mode": "source",
        "known_dependencies": known,
        "standalone_core": core,
        "standalone_gate": {"file": GATE_FILE, "ok": not gate_errors, "errors": gate_errors},
        "build_recipes": recipes,
        "violations": [v.as_dict() for v in violations],
        "ok": not violations,
    }


# ---- Optional artifact link / symbol audit (otool -L, nm -u) --------------------------------

def evaluate_otool_output(kind: str, artifact_path: str, otool_text: str) -> List[str]:
    errors: List[str] = []
    basename = pathlib.Path(artifact_path).name
    deps = [m.group(1) for m in (DEP_LINE_RE.match(ln) for ln in otool_text.splitlines()) if m]
    if not deps:
        errors.append("no direct dependencies parsed from otool -L output")
    for dep in deps:
        for needle in FORBIDDEN_DEP_SUBSTRINGS:
            if needle in dep:
                errors.append(f"forbidden direct dependency {dep!r} (matches {needle!r})")
        if kind in ("bundle", "executable"):
            if not dep.startswith(SYSTEM_DEP_PREFIXES):
                errors.append(f"non-system direct dependency {dep!r} for {kind}")
        elif kind == "dylib":
            if dep.startswith(SYSTEM_DEP_PREFIXES):
                continue
            if dep == f"@rpath/{basename}":
                continue
            errors.append(f"unexpected direct dependency {dep!r} for dylib (self @rpath basename {basename!r} or system only)")
        elif kind == "core":
            if not dep.startswith(SYSTEM_DEP_PREFIXES):
                errors.append(f"unexpected direct dependency {dep!r} for core dylib")
        else:
            errors.append(f"unknown artifact kind {kind!r}")
            break
    return errors


def evaluate_nm_output(kind: str, nm_text: str) -> List[str]:
    errors: List[str] = []
    symbols = []
    for ln in nm_text.splitlines():
        m = SYMBOL_LINE_RE.match(ln)
        if m:
            symbols.append(m.group(1))
    for sym in symbols:
        if FORBIDDEN_SYMBOL_RE.search(sym):
            errors.append(f"forbidden undefined symbol {sym!r}")
        if kind in ("dylib", "core") and sym in ("_dlopen", "_dlsym"):
            errors.append(f"dynamic loader import {sym!r} forbidden in {kind}")
    return errors


def audit_artifacts(items: Sequence[Tuple[str, str]]) -> Dict[str, object]:
    violations: List[Violation] = []
    results: Dict[str, Dict[str, object]] = {}
    for kind, path_str in items:
        path = pathlib.Path(path_str)
        entry: Dict[str, object] = {"kind": kind, "path": path_str}
        if not path.is_file():
            violations.append(Violation("artifact", f"{path_str}: missing artifact"))
            entry["ok"] = False
            entry["errors"] = ["missing artifact"]
            results[path_str] = entry
            continue
        errors: List[str] = []
        for tool, args, evaluator in (
            ("otool", ["otool", "-L", str(path)], lambda out: evaluate_otool_output(kind, str(path), out)),
            ("nm", ["nm", "-u", str(path)], lambda out: evaluate_nm_output(kind, out)),
        ):
            try:
                proc = subprocess.run(args, capture_output=True, text=True, check=False, timeout=30)
            except (OSError, subprocess.TimeoutExpired) as exc:
                errors.append(f"{tool} unavailable or failed: {exc}")
                continue
            if proc.returncode != 0:
                errors.append(f"{tool} exited {proc.returncode}: {proc.stderr.strip()}")
                continue
            errors.extend(evaluator(proc.stdout))
        for err in errors:
            violations.append(Violation("artifact", f"{path_str}: {err}"))
        entry["ok"] = not errors
        entry["errors"] = errors
        results[path_str] = entry
    return {
        "schema": SCHEMA,
        "mode": "artifacts",
        "artifacts": results,
        "violations": [v.as_dict() for v in violations],
        "ok": not violations,
    }


def self_test() -> int:
    failures: List[str] = []

    def check(cond: bool, msg: str) -> None:
        if not cond:
            failures.append(msg)

    standalone_macro = "NVMTL_NATIVE_" + "STANDALONE"
    switch = (
        f"#if defined({standalone_macro}) && {standalone_macro}\n"
        '#include \"nvmtl_vk_standalone.c\"\n'
        '#include \"nvmtl_native_vk_runtime.c\"\n'
        "#else\n#include \"nvmtl_vk.c\"\n#endif"
    )
    def umbrella_errors(text: str) -> List[str]:
        errors: List[str] = []
        if "#include <vulkan/" in text:
            errors.append("direct Vulkan header include")
        pos = text.find(switch)
        matches = [m.start() for m in re.finditer(r'^\s*#include\s+[<\"]nvmtl_vk\.c[>\"]', text, re.MULTILINE)]
        if pos < 0:
            errors.append("missing guarded backend switch")
        if pos < 0 or len(matches) != 1 or not (pos <= matches[0] < pos + len(switch)):
            errors.append("legacy include outside guarded branch")
        return errors
    check(not umbrella_errors(switch), "guarded standalone/legacy include switch rejected")
    check(any("legacy include outside guarded branch" in e for e in umbrella_errors(switch + '\n#include \"nvmtl_vk.c\"')),
          "unconditional legacy include was not rejected")
    check(any("direct Vulkan header include" in e for e in umbrella_errors(switch + "\n#include <vulkan/vulkan_core.h>")),
          "direct Vulkan header include was not rejected")

    # Comment / string masking must not hide real code tokens nor flag comments/strings.
    sample = (
        '/* dlopen(libvulkan) */\n'
        '// nvmtl_vk_init();\n'
        'const char *p = "libvulkan_radeon.dylib";\n'
        'int f(void) { return nvmtl_vk_init(); }\n'
    )
    cf = strip_c_comments(sample)
    code = mask_c_literals(cf)
    check("nvmtl_vk_init" in code, "code token lost after comment stripping")
    check("dlopen" not in code, "comment token leaked into code view")
    check("libvulkan_radeon" not in code, "string literal leaked into code view")
    hits = _find_pattern_hits(code, FORBIDDEN_CODE_PATTERNS)
    check(len(hits) == 1 and hits[0]["rule"] == "nvmtl_vk_call", "expected one nvmtl_vk_call hit")
    lits = extract_c_string_literals(cf)
    check(any("libvulkan_radeon.dylib" == s for s in lits), "string literal extraction failed")

    # otool evaluation: compiler dylib self @rpath + system libs is clean.
    good_otool = (
        "/tmp/libnullarc_air_nir.dylib:\n"
        "\t@rpath/libnullarc_air_nir.dylib (compatibility version 0.0.0, current version 0.0.0)\n"
        "\t/usr/lib/libc++.1.dylib (compatibility version 1.0.0, current version 1.0.0)\n"
        "\t/usr/lib/libSystem.B.dylib (compatibility version 1.0.0, current version 1.0.0)\n"
    )
    check(
        evaluate_otool_output("dylib", "/tmp/libnullarc_air_nir.dylib", good_otool) == [],
        "clean dylib otool output unexpectedly rejected",
    )
    bad_bundle = (
        "/tmp/NVMTLDriver.new:\n"
        "\t/usr/lib/libSystem.B.dylib (compatibility version 1.0.0, current version 1.0.0)\n"
        "\t@rpath/libvulkan_radeon.dylib (compatibility version 1.0.0, current version 1.0.0)\n"
    )
    errs = evaluate_otool_output("bundle", "/tmp/NVMTLDriver.new", bad_bundle)
    check(any("libvulkan" in e for e in errs), "bundle direct vulkan dep not rejected")
    check(any("non-system" in e for e in errs), "bundle rpath dep not rejected")

    # nm evaluation: LLVM/Vulkan symbols rejected; dlopen allowed only for driver bundle.
    good_nm = "                 _printf\n                 _dlopen\n"
    check(evaluate_nm_output("bundle", good_nm) == [], "clean bundle nm output unexpectedly rejected")
    check(any("dlopen" in e for e in evaluate_nm_output("dylib", good_nm)), "dylib dlopen not rejected")
    bad_nm = "                 _LLVMParseBitcodeInContext2\n                 _vkCreateInstance\n"
    errs = evaluate_nm_output("core", bad_nm)
    check(any("LLVM" in e for e in errs), "LLVM symbol not rejected")
    check(any("vkCreateInstance" in e for e in errs), "vk symbol not rejected")

    if failures:
        for f in failures:
            print(f"audit self-test FAIL: {f}", file=sys.stderr)
        return 1
    print("audit_native_g2_dependencies: self-test OK")
    return 0


def _print_text(report: Dict[str, object]) -> None:
    print(f"audit_native_g2_dependencies: schema={report['schema']} mode={report['mode']}")
    if report["mode"] == "source":
        print("Known current dependencies (allowed default-path edges):")
        for label, rows in report["known_dependencies"].items():
            locs = ", ".join(f"{r['file']}:{r['line']}" for r in rows)
            print(f"  {label}: {locs}")
        print("Candidate standalone G2 core TUs:")
        for rel, info in report["standalone_core"].items():
            status = "clean" if info.get("ok") else "VIOLATIONS"
            extra = " (zero-IOKit)" if info.get("zero_iokit") else ""
            print(f"  {rel}: {status}{extra}")
        print(f"Standalone gate {report['standalone_gate']['file']}: "
              f"{'clean' if report['standalone_gate']['ok'] else 'VIOLATIONS'}")
        for rel, info in report["build_recipes"].items():
            print(f"Build recipe {rel}: {'clean' if info.get('ok') else 'VIOLATIONS'}")
    else:
        for path, info in report["artifacts"].items():
            print(f"Artifact {path} [{info['kind']}]: {'clean' if info.get('ok') else 'VIOLATIONS'}")
    for v in report["violations"]:
        print(f"VIOLATION [{v['scope']}]: {v['detail']}", file=sys.stderr)
    print(f"Result: {'PASS' if report['ok'] else 'FAIL'} "
          f"({len(report['violations'])} violation(s))")


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--format", choices=("text", "json"), default="text")
    parser.add_argument("--artifact", action="append", default=[], metavar="KIND=PATH",
                        help="optional artifact to inspect with otool -L / nm -u; KIND=bundle|executable|dylib|core")
    parser.add_argument("--self-test", action="store_true", help="run built-in parser/evaluator self-tests")
    args = parser.parse_args(argv)

    if args.self_test:
        return self_test()

    artifact_items: List[Tuple[str, str]] = []
    for spec in args.artifact:
        if "=" not in spec:
            print(f"invalid --artifact {spec!r}: expected KIND=PATH", file=sys.stderr)
            return 2
        kind, path = spec.split("=", 1)
        if kind not in ("bundle", "executable", "dylib", "core"):
            print(f"invalid artifact kind {kind!r}", file=sys.stderr)
            return 2
        artifact_items.append((kind, path))

    report = audit_artifacts(artifact_items) if artifact_items else audit_source()
    if args.format == "json":
        print(json.dumps(report, indent=2, sort_keys=True))
    else:
        _print_text(report)
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
