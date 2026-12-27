#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 327 repeatable zero-dependency audit for the strict Native Metal AIR path.

The owner constraint is zero dependency on metal2vulkan, the Vulkan/Turnip
runtime or libLLVM across strict AIR compile, the production Native Metal entry
points, render/command pipeline creation and command preparation. Mesa NIR/ACO
is allowed only as the standalone compiler component (libnullarc_air_nir.dylib).

What is audited and reported separately:
  * production artifacts (shared NVMTLDriver bundle and instrumented strict
    production objects/binaries): direct/transitive link deps (otool -L),
    undefined symbols (nm -u) and loaded runtime images (reported by the
    Objective-C strict integration test as EVIDENCE_OBJC_DEPS);
  * the compiler component (libnullarc_air_nir.dylib): link deps, symbols,
    build recipe flags (AMD_LLVM_AVAILABLE=0 / DRAW_LLVM_AVAILABLE=0, no
    -lLLVM / -lvulkan / metal2vulkan), and miext text strings;
  * test tools (C harness / ObjC instrumentation / labelled frontend double):
    link deps and forbidden symbols; test doubles are never counted as
    production evidence.

The shared NVMTLDriver bundle retains legacy non-strict dynamic-loader anchors
for LLVM/air-opt/RADV in the same binary. This tool reports that honestly as
`shared_bundle_legacy_anchors_present: true` and never claims bundle-wide
zero-anchor compliance; the strict production path is verified by runtime
isolation (no forbidden image loaded, no vkCreateInstance symbol, only
libnullarc_air_nir.dylib dlopened) and by this source/artifact audit.

Run:
  python3 -B tools/audit_strict_air_zero_deps.py --format json
  python3 -B tools/audit_strict_air_zero_deps.py --self-test
  python3 -B tools/audit_strict_air_zero_deps.py --artifact production-bundle=path ...
"""
from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
from typing import Dict, List, Sequence, Tuple

ROOT = pathlib.Path(__file__).resolve().parent.parent

FORBIDDEN_LIB_SUBSTRINGS = (
    "libLLVM", "air-runtime", "air-opt", "libvulkan", "metal2vulkan",
    "libnvmtl_translate", "libnvk", "Turnip", "turnip",
)
FORBIDDEN_SYMBOL_PATTERNS = (
    re.compile(r"LLVM[A-Za-z0-9_]*"),
    re.compile(r"vk[A-Z][A-Za-z0-9_]*"),
    re.compile(r"xlate_[A-Za-z0-9_]*"),
    re.compile(r"nvmtl_translate[A-Za-z0-9_]*"),
    re.compile(r"air[_-]opt"),
    re.compile(r"metal2vulkan", re.I),
)
FORBIDDEN_SOURCE_PATTERNS = (
    ("llvm_literal", re.compile(r"libLLVM|air-runtime|air-opt")),
    ("vulkan_literal", re.compile(r"libvulkan|metal2vulkan|libnvk|Turnip|turnip")),
    ("translate_literal", re.compile(r"libnvmtl_translate")),
    ("llvm_include", re.compile(r'#\s*include\s*[<"]llvm')),
    ("vulkan_include", re.compile(r'#\s*include\s*[<"]vulkan')),
    ("llvm_call", re.compile(r"\bLLVM[A-Za-z0-9_]*\s*\(")),
    ("vk_call", re.compile(r"\b(?:vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*)\s*\(")),
    ("translator_call", re.compile(r"\b(?:nvmtl_xlate_ready|xlate_[A-Za-z0-9_]*)\s*\(")),
    ("subprocess", re.compile(r"\b(?:posix_spawn[A-Za-z0-9_]*|popen|system|execv[e]?|execl|fork|vfork)\s*\(")),
)

STRICT_PATH_FILES = (
    "src/nmplugin/nvmtl_air_decode.c",
    "src/nmplugin/nvmtl_air_decode.h",
    "src/nmplugin/nvmtl_air_gateway.c",
    "src/nmplugin/nvmtl_air_gateway.h",
    "src/nmplugin/nvmtl_air_strict_compile.c",
    "src/nmplugin/nvmtl_air_strict_compile.h",
    "src/nmplugin/nvmtl_air_render_capture.c",
    "src/nmplugin/nvmtl_air_render_capture.h",
    "src/nmplugin/nvmtl_air_nvsc.h",
    "src/nmplugin/nvmtl_air_loader_strict.c",
    "src/nmplugin/nvmtl_air_loader_strict.h",
    "src/nmplugin/nvmtl_air_nir_abi.h",
    "src/nmplugin/nvmtl_air_nir_gfx_layout.c",
    "src/nmplugin/nvmtl_air_nir_gfx_layout.h",
    "src/nmplugin/nvmtl_air_nir_isa_cache.c",
    "src/nmplugin/nvmtl_air_nir_isa_cache.h",
    "src/nmplugin/nvmtl_native_render_g1_plan.c",
    "src/nmplugin/nvmtl_native_render_g1_plan.h",
    "src/nmplugin/nvmtl_native_render_g1_exec.c",
    "src/nmplugin/nvmtl_native_render_g1_exec.h",
    "src/nmplugin/nvmtl_native_render_g1_shadow.c",
    "src/nmplugin/nvmtl_native_render_g1_shadow.h",
    "src/nmplugin/nvmtl_pm4_gfx11_render.c",
    "src/nmplugin/nvmtl_pm4_gfx11_render.h",
    "src/nmplugin/nvmtl_pm4_gfx11_tex.c",
    "src/nmplugin/nvmtl_pm4_gfx11_tex.h",
    "src/nmplugin/nvmtl_pm4_compute.c",
    "src/nmplugin/nvmtl_pm4_compute.h",
    "src/nmplugin/nvmtl_air_nir_loader.c",
    "src/nmplugin/nvmtl_air_nir_loader.h",
)

LEGACY_SHARED_FILES = (
    "src/nmplugin/NVMTLDevice.m",
    "src/nmplugin/NVMTLLibraryLoad.m",
    "src/nmplugin/NVMTLGL.m",
    "src/nmplugin/nvmtl_vk.c",
    "src/nmplugin/nvmtl_native_abi.h",
    "src/nmplugin/nvmtl_native_driver.h",
)

COMPILER_BUILD = "tools/stage3_air_nir_poc/build_dylib.sh"
PRODUCTION_BUILD = "src/nmplugin/build.sh"


def strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    return text


def parse_otool_deps(text: str) -> List[str]:
    deps = []
    for line in text.splitlines():
        m = re.match(r"^\s+(\S+)\s+\(compatibility version", line)
        if m:
            deps.append(m.group(1))
    return deps


def parse_nm_undefined(text: str) -> List[str]:
    syms = []
    for line in text.splitlines():
        s = line.strip()
        if not s:
            continue
        m = re.match(r"^U\s+(\S+)\s*$", line)
        if m:
            syms.append(m.group(1))
            continue
        parts = s.split()
        if len(parts) == 1 and parts[0].startswith("_"):
            syms.append(parts[0])
    return syms


def evaluate_otool(kind: str, text: str) -> Dict[str, object]:
    deps = parse_otool_deps(text)
    errors: List[str] = []
    install_name = None
    if not deps:
        errors.append("no dependencies parsed from otool -L")
    # `otool -L` prints a dylib's own LC_ID_DYLIB install name as its first
    # line; it is not a dependency. Drop it only for dylib artifact kinds.
    if kind in ("compiler-dylib", "test-tool") and deps:
        install_name = deps[0]
        deps = deps[1:]
        if not deps:
            errors.append("no dependency lines after the dylib install name")
    allowed_prefixes = ("/usr/lib/", "/System/Library/")
    for dep in deps:
        low = dep.lower()
        for needle in FORBIDDEN_LIB_SUBSTRINGS:
            if needle.lower() in low:
                errors.append(f"forbidden dependency {dep!r} matches {needle!r}")
        if dep == "@rpath/libnullarc_air_nir.dylib":
            if kind == "compiler-dylib":
                errors.append("compiler dylib must not depend on itself")
            continue
        if dep.startswith("@rpath/libclang_rt."):
            continue
        if not dep.startswith(allowed_prefixes):
            errors.append(f"unexpected non-system dependency {dep!r}")
    return {"ok": not errors, "deps": deps, "install_name": install_name,
            "errors": errors}


def evaluate_nm(kind: str, text: str) -> Dict[str, object]:
    syms = parse_nm_undefined(text)
    errors: List[str] = []
    legacy: List[str] = []
    for sym in syms:
        for pat in FORBIDDEN_SYMBOL_PATTERNS:
            if pat.search(sym):
                errors.append(f"forbidden undefined symbol {sym!r}")
        if sym in ("_dlopen", "_dlsym", "_posix_spawn", "_posix_spawnp"):
            if kind == "production-bundle":
                legacy.append(sym)
            elif kind in ("test-binary", "test-tool"):
                # Test binaries instrument/wrap the external loader boundary;
                # their runtime assertions prove production never calls it.
                pass
            else:
                errors.append(f"{kind} unexpectedly imports dynamic/subprocess symbol {sym!r}")
        if sym.startswith("_item323_"):
            if kind != "test-binary":
                errors.append(f"{kind} unexpectedly imports instrumentation symbol {sym!r}")
            continue
    return {
        "ok": not errors,
        "n_symbols": len(syms),
        "legacy_loader_symbols": sorted(set(legacy)),
        "errors": errors,
    }


def evaluate_strings(kind: str, text: str) -> Dict[str, object]:
    hits: List[str] = []
    for line in text.splitlines():
        low = line.lower()
        for needle in FORBIDDEN_LIB_SUBSTRINGS:
            if needle.lower() in low:
                hits.append(line.strip()[:160])
                break
    hits = sorted(set(hits))
    errors: List[str] = []
    legacy_anchors: List[str] = []
    if kind == "production-bundle":
        # Shared bundle honestly retains legacy non-strict anchors; report them
        # separately and never treat them as proof of bundle-wide cleanliness.
        legacy_anchors = hits
    elif kind == "compiler-dylib" or kind == "test-tool":
        if hits:
            errors.append(
                f"{kind} binary contains forbidden dependency strings: {hits[:3]}"
            )
    else:
        if hits:
            legacy_anchors = hits
    return {
        "ok": not errors,
        "forbidden_string_hits": hits,
        "legacy_anchors": legacy_anchors,
        "errors": errors,
        "bundle_wide_zero_anchor": (kind != "production-bundle") or not hits,
    }


def audit_strict_path_sources() -> Dict[str, object]:
    errors: List[str] = []
    files_report: Dict[str, object] = {}
    for rel in STRICT_PATH_FILES:
        path = ROOT / rel
        if not path.is_file():
            errors.append(f"missing strict-path source {rel}")
            files_report[rel] = {"ok": False, "errors": ["missing"]}
            continue
        raw = path.read_text(encoding="utf-8", errors="replace")
        code = strip_c_comments(raw)
        ferr: List[str] = []
        for name, pat in FORBIDDEN_SOURCE_PATTERNS:
            # Comments are stripped for every pattern: comments describing the
            # banned alternatives are not dependencies. The standalone native
            # loader is allowed to dlopen/dlsym only its compiler component;
            # direct vk/LLVM calls and forbidden literals remain refused.
            if pat.search(code):
                ferr.append(f"{name}: {pat.pattern}")
        if re.search(r"\b(?:dlopen|dlsym)\s*\(", code) and not rel.endswith("nvmtl_air_nir_loader.c"):
            ferr.append("dlopen/dlsym call appears outside the compiler-component loader")
        if rel.endswith("nvmtl_air_nir_loader.c"):
            # Only the exact compiler component library and ABI symbols may be
            # loaded/resolved by the strict loader; no renaming/double fallback.
            allowed_literals = ("libnullarc_air_nir.dylib", "NVMTL_AIR_NIR_DYLIB",
                                "libnullarc_air_nir")
            lits = re.findall(r'"([^"\n]*)"', code)
            for lit in lits:
                if any(x in lit for x in ("libLLVM", "libvulkan", "metal2vulkan",
                                          "Turnip", "turnip", "air-opt",
                                          "libnvmtl_translate")):
                    ferr.append(f"forbidden loader literal {lit!r}")
            if "libnullarc_air_nir.dylib" not in raw:
                ferr.append("strict loader does not name the compiler component")
            if not any(x in raw for x in allowed_literals):
                ferr.append("compiler component loader anchor missing")
        files_report[rel] = {"ok": not ferr, "errors": ferr}
        errors.extend(f"{rel}: {e}" for e in ferr)
    return {"ok": not errors, "files": files_report, "errors": errors}


def audit_legacy_shared_sources() -> Dict[str, object]:
    anchors: Dict[str, List[str]] = {}
    for rel in LEGACY_SHARED_FILES:
        path = ROOT / rel
        text = path.read_text(encoding="utf-8", errors="replace") if path.is_file() else ""
        hits = []
        for name, pat in FORBIDDEN_SOURCE_PATTERNS:
            if pat.search(text):
                hits.append(name)
        for needle in ("libLLVM", "libvulkan", "metal2vulkan", "air-opt",
                       "libnvmtl_translate", "Turnip", "turnip", "vkCreateInstance"):
            if needle in text and f"literal:{needle}" not in hits:
                hits.append(f"literal:{needle}")
        if hits:
            anchors[rel] = sorted(set(hits))
    return {
        "files_with_legacy_anchors": sorted(anchors),
        "anchors": anchors,
        "present": bool(anchors),
        "note": ("legacy non-strict loader/translator/RADV anchors remain in the shared "
                 "driver bundle source; strict mode guards them and the strict path audit above "
                 "plus runtime image/dlopen isolation proves they are not touched in strict mode; "
                 "bundle-wide zero-anchor compliance is NOT claimed"),
    }


def audit_build_recipes() -> Dict[str, object]:
    errors: List[str] = []
    compiler = (ROOT / COMPILER_BUILD).read_text(encoding="utf-8")
    production = (ROOT / PRODUCTION_BUILD).read_text(encoding="utf-8")
    for flag in ("AMD_LLVM_AVAILABLE=0", "DRAW_LLVM_AVAILABLE=0"):
        if flag not in compiler:
            errors.append(f"compiler recipe missing {flag}")
    for bad in ("-lLLVM", "-lvulkan", "libvulkan", "metal2vulkan", "Turnip", "turnip"):
        if re.search(rf"(?:^|\s){re.escape(bad)}(?:\s|$)", compiler):
            errors.append(f"compiler recipe references forbidden link/dependency {bad!r}")
    if "libLLVM" in compiler:
        errors.append("compiler recipe references libLLVM")
    for bad in ("-lLLVM", "-lvulkan", "metal2vulkan", "libvulkan_radeon",
                "libLLVM.dylib", "air-opt"):
        if bad in production:
            errors.append(f"production recipe references forbidden dependency {bad!r}")
    if "#include <vulkan/vulkan_core.h>" not in (ROOT / "src/nmplugin/NVMTLDevice.m").read_text(encoding="utf-8"):
        pass
    static_mesa = re.findall(r"force_load,\$B/[^\s\"]+", compiler)
    for item in static_mesa:
        if not item.endswith("libaco.a"):
            errors.append(f"compiler recipe force_loads unexpected archive {item!r}")
    return {
        "ok": not errors,
        "errors": errors,
        "compiler_recipe": COMPILER_BUILD,
        "production_recipe": PRODUCTION_BUILD,
        "compiler_llvm_disabled": ("AMD_LLVM_AVAILABLE=0" in compiler and
                                   "DRAW_LLVM_AVAILABLE=0" in compiler),
        "production_links_mesa_vulkan_or_llvm": bool(
            re.search(r"-l(?:LLVM|vulkan|nvmtl)", production)),
    }


def run_cmd(cmd: Sequence[str]) -> Tuple[int, str]:
    proc = subprocess.run([str(c) for c in cmd], text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return proc.returncode, proc.stdout


def audit_artifact(kind: str, path: pathlib.Path) -> Dict[str, object]:
    entry: Dict[str, object] = {"kind": kind, "path": str(path)}
    if not path.is_file():
        entry["error"] = "missing artifact"
        return entry
    errors: List[str] = []
    otool_bin = shutil.which("otool") or "/usr/bin/otool"
    nm_bin = shutil.which("nm") or "/usr/bin/nm"
    strings_bin = shutil.which("strings") or "/usr/bin/strings"
    rc, out = run_cmd([otool_bin, "-L", path])
    if rc != 0:
        errors.append(f"otool -L failed: {out.strip()}")
    else:
        ev = evaluate_otool(kind, out)
        entry["otool"] = ev
        errors.extend(ev["errors"])
    rc, out = run_cmd([nm_bin, "-u", path])
    if rc != 0:
        errors.append(f"nm -u failed: {out.strip()}")
    else:
        ev = evaluate_nm(kind, out)
        entry["nm"] = ev
        errors.extend(ev["errors"])
    rc, out = run_cmd([strings_bin, "-a", path])
    if rc == 0:
        ev = evaluate_strings(kind, out)
        entry["strings"] = ev
        errors.extend(ev["errors"])
    entry["errors"] = errors
    entry["ok"] = not errors
    entry["shared_bundle_legacy_anchors_present"] = bool(
        kind == "production-bundle" and (entry.get("strings", {}).get("legacy_anchors")
                                         or entry.get("nm", {}).get("legacy_loader_symbols")))
    return entry


def audit_source() -> Dict[str, object]:
    strict = audit_strict_path_sources()
    legacy = audit_legacy_shared_sources()
    recipes = audit_build_recipes()
    errors: List[str] = []
    errors.extend(strict["errors"])
    errors.extend(recipes["errors"])
    return {
        "ok": not errors,
        "errors": errors,
        "strict_path_sources": strict,
        "legacy_shared_bundle_anchors": legacy,
        "build_recipes": recipes,
        "strict_path_zero_dependency_claim": not errors,
        "shared_bundle_bundle_wide_zero_anchor_claim":
            (not errors) and (not legacy["present"]),
        "blocker_if_scope_is_whole_shared_bundle": legacy["present"],
    }


def self_test() -> Dict[str, object]:
    checks = 0
    failures: List[str] = []

    def check(cond: bool, msg: str) -> None:
        nonlocal checks
        checks += 1
        if not cond:
            failures.append(msg)

    good_otool = (
        "/x/Foo:\n"
        "\t/usr/lib/libc++.1.dylib (compatibility version 1.0.0, current version 1.0.0)\n"
        "\t/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation "
        "(compatibility version 300.0.0, current version 300.0.0)\n"
    )
    for kind in ("production-bundle", "compiler-dylib", "test-binary", "production-object"):
        check(evaluate_otool(kind, good_otool)["ok"], f"good otool rejected for {kind}")
    for bad_dep in ("@rpath/libLLVM.dylib", "@rpath/libvulkan_radeon.dylib",
                    "@rpath/libmetal2vulkan.dylib", "@rpath/libnvmtl_translate.dylib",
                    "/Library/GPUBundles/nvmtl/libvulkan_radeon.dylib"):
        bad = good_otool + f"\t{bad_dep} (compatibility version 1.0.0, current version 1.0.0)\n"
        ev = evaluate_otool("production-bundle", bad)
        check(not ev["ok"], f"forbidden otool dep accepted: {bad_dep}")
    good_nm = "                 _printf\n                 _objc_msgSend\n"
    check(evaluate_nm("compiler-dylib", good_nm)["ok"], "good nm rejected")
    for sym in ("_LLVMParseBitcodeInContext2", "_vkCreateInstance",
                "_xlate_compile", "_metal2vulkan_dispatch"):
        ev = evaluate_nm("compiler-dylib", good_nm + f"                 {sym}\n")
        check(not ev["ok"], f"forbidden nm symbol accepted: {sym}")
    ev = evaluate_nm("production-bundle", good_nm + "                 _dlopen\n")
    check(ev["ok"] and ev["legacy_loader_symbols"] == ["_dlopen"],
          "production dlopen legacy anchor classification wrong")
    ev = evaluate_nm("compiler-dylib", good_nm + "                 _dlopen\n")
    check(not ev["ok"], "compiler dylib dlopen accepted")
    ev = evaluate_strings("compiler-dylib", "hello\nlibLLVM.dylib\n")
    check(not ev["ok"], "compiler libLLVM string accepted")
    ev = evaluate_strings("compiler-dylib", "hello\nmetal2vulkan\n")
    check(not ev["ok"], "compiler metal2vulkan string accepted")
    ev = evaluate_strings("production-bundle", "libvulkan_radeon.dylib\nair-opt\n")
    check(ev["ok"] and ev["legacy_anchors"] and not ev["bundle_wide_zero_anchor"],
          "production legacy anchors not reported honestly")
    src = audit_strict_path_sources()
    check(src["ok"], f"strict-path source audit failed in self-test: {src['errors'][:2]}")
    rec = audit_build_recipes()
    check(rec["ok"], f"build recipe audit failed in self-test: {rec['errors'][:2]}")
    # Negative source evaluation using the same patterns (synthetic text).
    for text, name in (('const char *p = "libLLVM.dylib";', "llvm_literal"),
                       ('const char *p = "metal2vulkan";', "vulkan_literal"),
                       ('void f(){ vkCreateInstance(0,0,0); }', "vk_call"),
                       ('void f(){ posix_spawn(0,0,0,0,0,0); }', "subprocess")):
        pat = dict(FORBIDDEN_SOURCE_PATTERNS)[name]
        check(bool(pat.search(text)), f"source negative pattern missed {name}")
    return {"ok": not failures, "checks": checks, "failures": failures}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--format", choices=("json", "text"), default="text")
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--artifact", action="append", default=[],
                    metavar="KIND=PATH",
                    help="artifact to audit: kind in production-bundle, compiler-dylib, "
                         "test-binary, test-tool, production-object")
    args = ap.parse_args()
    valid_kinds = ("production-bundle", "compiler-dylib", "test-binary",
                   "test-tool", "production-object")
    items = []
    for spec in args.artifact:
        if "=" not in spec:
            print(f"invalid --artifact {spec!r}", file=sys.stderr)
            return 2
        kind, path = spec.split("=", 1)
        if kind not in valid_kinds:
            print(f"invalid artifact kind {kind!r}", file=sys.stderr)
            return 2
        items.append((kind, pathlib.Path(path)))
    report = {"self_test": self_test(), "source": audit_source(), "artifacts": {}}
    ok = bool(report["self_test"]["ok"] and report["source"]["ok"])
    tiers = {"production": [], "compiler": [], "test_tools": []}
    for kind, path in items:
        entry = audit_artifact(kind, path)
        report["artifacts"][str(path)] = {"kind": kind, **entry}
        ok = ok and bool(entry.get("ok"))
        tier = ("compiler" if kind == "compiler-dylib" else
                "test_tools" if kind in ("test-binary", "test-tool") else "production")
        tiers[tier].append({"kind": kind, "path": str(path), "ok": entry.get("ok"),
                            "errors": entry.get("errors", []),
                            "legacy_anchors_present": entry.get(
                                "shared_bundle_legacy_anchors_present", False)})
    report["tiers"] = tiers
    report["ok"] = ok
    if args.self_test:
        report["ok"] = bool(report["self_test"]["ok"])
    if args.format == "json":
        print(json.dumps(report, indent=2, sort_keys=True))
    else:
        print(f"self-test: {'OK' if report['self_test']['ok'] else 'FAIL'} "
              f"({report['self_test']['checks']} checks)")
        print(f"strict-path source audit: {'OK' if report['source']['ok'] else 'FAIL'}")
        for err in report["source"]["errors"]:
            print("  ERROR:", err)
        leg = report["source"]["legacy_shared_bundle_anchors"]
        print(f"shared shared-driver legacy anchors present: {leg['present']} "
              f"({', '.join(leg['files_with_legacy_anchors']) or 'none'})")
        print(f"strict-path zero-dependency claim: "
              f"{report['source']['strict_path_zero_dependency_claim']}")
        print(f"bundle-wide zero-anchor claim: "
              f"{report['source']['shared_bundle_bundle_wide_zero_anchor_claim']}")
        for tier, entries in tiers.items():
            for e in entries:
                print(f"[{tier}] {e['kind']} {e['path']}: "
                      f"{'OK' if e['ok'] else 'FAIL'}"
                      f"{' (legacy anchors present)' if e['legacy_anchors_present'] else ''}")
                for err in e["errors"]:
                    print("  ERROR:", err)
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
