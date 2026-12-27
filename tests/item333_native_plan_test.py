#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 333 3F native unified immutable command plan runner.

Strictly CPU-only and hermetic:
  * audits the new src/native/plan/ sources for boundary, dependency and
    no-raw-pointer/no-PM4-rewrite invariants;
  * compiles the real production plan core + 2I/2L capture adapters together
    with the existing pure-C capture modules into a static archive and links
    the Item 333 C harness against that archive and the real capture objects;
  * runs normal and negative tests under ASan/UBSan and again in a release
    build, checking deterministic evidence lines;
  * audits object/test imports and dynamic dependencies (nm -u, otool -L) to
    prove zero dependency on metal2vulkan, Vulkan/Turnip/RADV or LLVM.

The NVSC fixtures are synthetic and injected through the real 2I/2L capture
modules; this proves offline 3F plan behavior only, never GPU execution,
pixel output or whole-driver readiness.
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
TEST_C = ROOT / "tests" / "item333_native_plan_test.c"
PLAN_SOURCES = [
    "src/native/plan/nvmtl_native_plan_abi.h",
    "src/native/plan/nvmtl_native_plan.h",
    "src/native/plan/nvmtl_native_plan.c",
    "src/native/plan/nvmtl_native_plan_capture.h",
    "src/native/plan/nvmtl_native_plan_capture.c",
]
CAPTURE_MODULES = [
    "src/nmplugin/nvmtl_air_compute_capture.c",
    "src/nmplugin/nvmtl_air_render_capture.c",
    "src/nmplugin/nvmtl_air_nir_loader.c",
    "src/nmplugin/nvmtl_native_compute.c",
    "src/nmplugin/nvmtl_pm4_compute.c",
    "src/nmplugin/nvmtl_pm4_gfx11_render.c",
    "src/nmplugin/nvmtl_pm4_gfx11_tex.c",
    "src/nmplugin/nvmtl_native_render_g1_plan.c",
    "src/nmplugin/nvmtl_native_render_g1_exec.c",
]
FORBIDDEN_IMPORT_RE = re.compile(
    r"^(?:_?)(?:dlopen|dlsym|posix_spawn[A-Za-z0-9_]*|popen|system|execve|execl|execv|fork|"
    r"vfork|LLVM[A-Za-z0-9_]*|vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*|"
    r"xlate_[A-Za-z0-9_]*|nvmtl_xlate_ready|nvmtl_translate[A-Za-z0-9_]*|"
    r"nvmtl_native_submit|nvmtl_pm4_batch_submit|nvmtl_air_strict_[A-Za-z0-9_]*)$"
)
FORBIDDEN_DEP_SUBSTRINGS = (
    "libLLVM", "air-opt", "libvulkan", "vulkan", "metal2vulkan", "libnvmtl_translate",
    "radeon", "Radeon", "turnip", "Turnip", "RADV", "radv", "Metal", "IOKit",
)
LIBC_ALLOWED = {
    "_calloc", "_free", "_realloc", "_memcmp", "_memcpy", "_memset", "_vsnprintf",
    "_strlen", "_strcmp", "_strncmp", "_strcpy", "_snprintf", "_abort",
    # compiler-inserted runtime helpers (not library dependencies)
    "___bzero", "___stack_chk_fail", "___stack_chk_guard",
    "____chkstk_darwin", "___chkstk_darwin",
}
CAPTURE_API_ALLOWED = {
    "_nvmtl_air_compute_capture_validate",
    "_nvmtl_air_compute_capture_dispatch_count",
    "_nvmtl_air_compute_capture_dispatch_record",
    "_nvmtl_air_compute_status_str",
    "_nvmtl_air_render_capture_validate",
    "_nvmtl_air_render_capture_draw_count",
    "_nvmtl_air_render_capture_draw_record",
    "_nvmtl_air_render_status_str",
}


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


def nice_cmd(*args: str) -> list[str]:
    return ["nice", "-n", "15", *args]


def audit_sources(failures: list[str]) -> None:
    text = {rel: read(rel) for rel in PLAN_SOURCES}
    joined = "\n".join(text.values())

    required = {
        "src/native/plan/nvmtl_native_plan_abi.h": [
            "nvmtl_native_resource_handle_t", "nvmtl_native_submission_t",
            "nvmtl_native_resource_ops_t", "nvmtl_native_queue_ops_t",
            "nvmtl_native_completion_ops_t", "NVMTL_NATIVE_PLAN_ABI_VERSION",
            "nvmtl_native_resource_handle_make",
        ],
        "src/native/plan/nvmtl_native_plan.h": [
            "nvmtl_native_plan_builder_create", "nvmtl_native_plan_builder_finalize",
            "nvmtl_native_plan_validate", "nvmtl_native_plan_submit",
            "nvmtl_native_plan_completion_init", "nvmtl_native_plan_digest",
            "NVMTL_NATIVE_PLAN_ERR_BUDGET_PASSES",
            "NVMTL_NATIVE_PLAN_ERR_BUDGET_ENCODING",
            "NVMTL_NATIVE_PLAN_ERR_BOUNDS",
            "NVMTL_NATIVE_PLAN_ERR_SEQUENCE",
        ],
        "src/native/plan/nvmtl_native_plan_capture.h": [
            "nvmtl_native_plan_build_from_sources",
            "nvmtl_native_plan_build_from_compute_capture",
            "nvmtl_native_plan_build_from_render_capture",
            "nvmtl_native_plan_verify_sources",
            "nvmtl_native_plan_encoding_digest",
        ],
        "src/native/plan/nvmtl_native_plan.c": [
            "_Static_assert",  # not required in .c; harmless check removed below
        ],
    }
    for rel, tokens in required.items():
        for tok in tokens:
            if rel.endswith(".c") and tok == "_Static_assert":
                continue
            if tok not in text[rel]:
                failures.append(f"{rel} missing required token {tok!r}")

    cap = text["src/native/plan/nvmtl_native_plan_capture.c"]
    for tok in (
        "_Static_assert(",
        "nvmtl_air_compute_capture_validate(",
        "nvmtl_air_compute_capture_dispatch_count(",
        "nvmtl_air_compute_capture_dispatch_record(",
        "nvmtl_air_render_capture_validate(",
        "nvmtl_air_render_capture_draw_count(",
        "nvmtl_air_render_capture_draw_record(",
        "nvmtl_native_plan_encoding_digest(",
        "nvmtl_native_plan_verify_sources(",
    ):
        if tok not in cap:
            failures.append(f"capture adapter missing token {tok!r}")

    # Boundary isolation: no forbidden includes/calls or dependency names.
    for bad, pat in (
        ("dlopen call", r"\bdlopen\s*\("),
        ("dlsym call", r"\bdlsym\s*\("),
        ("posix_spawn call", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
        ("popen/system call", r"\b(?:popen|system)\s*\("),
        ("getenv call", r"\b(?:getenv|setenv|unsetenv)\s*\("),
        ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
        ("Vulkan call", r"\b(?:vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*)\s*\("),
        ("device submit call",
         r"\b(?:nvmtl_native_submit|nvmtl_pm4_batch_submit|"
         r"nvmtl_vk_cmd_dispatch_threads)\s*\("),
        ("LLVM include", r'#\s*include\s*[<"](?:llvm|LLVM)'),
        ("Vulkan include", r'#\s*include\s*[<"]vulkan'),
        ("Metal include", r'#\s*include\s*[<"](?:Metal|metal)'),
        ("IOKit include", r'#\s*include\s*[<"]IOKit'),
        ("dlfcn include", r'#\s*include\s*[<"]dlfcn\.h'),
        ("spawn include", r'#\s*include\s*[<"]spawn\.h'),
    ):
        if re.search(pat, joined):
            failures.append(f"plan sources must not contain {bad}")
    for needle in ("libLLVM", "libvulkan", "metal2vulkan", "libnvmtl_translate",
                   "air-opt", "Turnip", "RADV"):
        if needle in joined:
            failures.append(f"plan sources must not reference {needle!r}")

    # No raw backing address field may exist in the value plan representation.
    plan_h = text["src/native/plan/nvmtl_native_plan.h"]
    for bad in ("target_base", "vertex_base", "fragment_base", "buffer_base",
                "pm4_ib[", "user_data["):
        if bad in plan_h:
            failures.append(f"plan.h must not carry raw capture field {bad!r}")
    for bad in ("target_base", "vertex_base", "fragment_base", "buffer_base"):
        if bad in cap:
            failures.append(f"capture adapter must drop {bad!r}")
    if "memcpy(" in cap and "pm4_ib" in cap:
        for line in cap.splitlines():
            if "memcpy" in line and "pm4_ib" in line:
                failures.append("capture adapter must not copy PM4 bytes into a plan")
    # The core must be self-contained (no capture/AIR/PM4 includes).
    core_c = text["src/native/plan/nvmtl_native_plan.c"]
    core_h = text["src/native/plan/nvmtl_native_plan.h"]
    for bad in ("nvmtl_air_", "nvmtl_pm4", "nvmtl_native_compute",
                "nvmtl_air_nir", "nvmtl_air_render", "nvmtl_vk"):
        if bad in core_c or bad in core_h:
            failures.append(f"plan core must not reference {bad!r}")

    # Documentation record must exist and state offline limits clearly.
    doc_rel = "docs/item333-native-command-plan.md"
    if not (ROOT / doc_rel).exists():
        failures.append(f"missing documentation {doc_rel}")
    else:
        doc = read(doc_rel)
        for tok in ("3F", "2I", "2L", "3D", "3E", "3G", "b8d39de",
                    "make", "PR", "limits", "not claimed"):
            if tok.lower() not in doc.lower():
                failures.append(f"{doc_rel} missing topic {tok!r}")


def compile_unit(cc: str, tmp: pathlib.Path, out_name: str, src: str,
                 *, sanitize: bool, extra: list[str] | None = None) -> pathlib.Path:
    obj = tmp / f"{out_name}.o"
    cmd = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2"]
    if sanitize:
        cmd = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
               "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    cmd += ["-Isrc/nmplugin", "-Isrc/native/plan"]
    if extra:
        cmd += extra
    cmd += ["-c", src, "-o", str(obj)]
    proc = run(nice_cmd(*cmd))
    if proc.returncode != 0:
        raise RuntimeError(f"compile failed for {src}:\n{proc.stdout}")
    return obj


def build_tree(cc: str, tmp: pathlib.Path, label: str, *, sanitize: bool,
               link_archive: bool) -> tuple[pathlib.Path, pathlib.Path]:
    root = tmp / label
    root.mkdir(parents=True, exist_ok=True)
    plan_core = compile_unit(cc, root, "nvmtl_native_plan",
                             "src/native/plan/nvmtl_native_plan.c", sanitize=sanitize)
    plan_cap = compile_unit(cc, root, "nvmtl_native_plan_capture",
                            "src/native/plan/nvmtl_native_plan_capture.c",
                            sanitize=sanitize)
    archive = root / "libnullarc_native_plan.a"
    proc = run(["ar", "rcs", str(archive), str(plan_core), str(plan_cap)])
    if proc.returncode != 0:
        raise RuntimeError(f"archive creation failed:\n{proc.stdout}")

    objs: list[pathlib.Path] = []
    for src in CAPTURE_MODULES:
        extra = None
        if src.endswith("nvmtl_air_nir_loader.c"):
            extra = ["-Ddlopen=test_dlopen", "-Ddlsym=test_dlsym"]
        objs.append(compile_unit(cc, root, pathlib.Path(src).stem, src,
                                 sanitize=sanitize, extra=extra))
    test_obj = compile_unit(cc, root, "item333_native_plan_test", str(TEST_C.relative_to(ROOT)),
                            sanitize=sanitize)
    binary = root / "item333_native_plan_test"
    link = [cc, "-std=c11"]
    if sanitize:
        link += ["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    link += ["-Isrc/nmplugin", "-Isrc/native/plan", str(test_obj)]
    if link_archive:
        link.append(str(archive))
    else:
        link += [str(plan_core), str(plan_cap)]
    link += [str(o) for o in objs]
    link += ["-Wl,-dead_strip", "-o", str(binary)]
    proc = run(nice_cmd(*link))
    if proc.returncode != 0:
        raise RuntimeError(f"link failed ({label}):\n{proc.stdout}")
    return binary, archive


def undefined_symbols(obj: pathlib.Path) -> list[str]:
    proc = run(["nm", "-u", str(obj)])
    if proc.returncode != 0:
        raise RuntimeError(f"nm -u failed for {obj}:\n{proc.stdout}")
    syms = []
    for line in proc.stdout.splitlines():
        line = line.strip()
        if not line:
            continue
        parts = line.split()
        syms.append(parts[-1])
    return sorted(set(syms))


def defined_global_symbols(path: pathlib.Path) -> list[str]:
    proc = run(["nm", "-g", "--defined-only", str(path)])
    if proc.returncode != 0:
        raise RuntimeError(f"nm -g failed for {path}:\n{proc.stdout}")
    syms = []
    for line in proc.stdout.splitlines():
        parts = line.strip().split()
        if len(parts) >= 3:
            sym = parts[-1]
            if sym.startswith("_"):
                sym = sym[1:]
            syms.append(sym)
    return sorted(set(syms))


def audit_dependencies(tmp: pathlib.Path, release_bin: pathlib.Path,
                       archive: pathlib.Path, failures: list[str]) -> dict:
    # Audit dedicated non-sanitized objects compiled in the release tree.
    rel_objs = {p.stem: p for p in (tmp / "release").glob("*.o")}
    core = rel_objs.get("nvmtl_native_plan")
    adapter = rel_objs.get("nvmtl_native_plan_capture")
    if not core or not adapter:
        failures.append("missing release plan objects for dependency audit")
        return {}
    core_syms = undefined_symbols(core)
    for sym in core_syms:
        if sym not in LIBC_ALLOWED:
            failures.append(f"plan core imports unexpected symbol {sym}")
    if core_syms:
        if any(s.startswith("_nvmtl") for s in core_syms):
            failures.append("plan core must not import capture/driver symbols")

    adapter_syms = undefined_symbols(adapter)
    allowed_adapter = LIBC_ALLOWED | CAPTURE_API_ALLOWED
    for sym in adapter_syms:
        if sym.startswith("_nvmtl_native_plan_"):
            continue
        if sym not in allowed_adapter:
            failures.append(f"capture adapter imports unexpected symbol {sym}")
    for need in (
        "_nvmtl_air_compute_capture_validate",
        "_nvmtl_air_compute_capture_dispatch_record",
        "_nvmtl_air_render_capture_validate",
        "_nvmtl_air_render_capture_draw_record",
    ):
        if need not in adapter_syms:
            failures.append(f"capture adapter missing reuse import {need}")

    archive_defined = defined_global_symbols(archive)
    for need in (
        "nvmtl_native_plan_submit", "nvmtl_native_plan_validate",
        "nvmtl_native_plan_digest", "nvmtl_native_plan_build_from_sources",
        "nvmtl_native_plan_verify_sources", "nvmtl_native_plan_encoding_digest",
    ):
        if need not in archive_defined:
            failures.append(f"static archive missing public symbol {need}")

    bin_syms = undefined_symbols(release_bin)
    for sym in bin_syms:
        if FORBIDDEN_IMPORT_RE.match(sym):
            failures.append(f"release test binary imports forbidden symbol {sym}")

    proc = run(["otool", "-L", str(release_bin)])
    if proc.returncode != 0:
        failures.append(f"otool -L failed: {proc.stdout.strip()}")
        dylibs = []
    else:
        dylibs = []
        for line in proc.stdout.splitlines()[1:]:
            if not line.strip():
                continue
            dep = line.strip().split(" (", 1)[0]
            dylibs.append(dep)
            low = dep.lower()
            if any(sub.lower() in low for sub in FORBIDDEN_DEP_SUBSTRINGS):
                failures.append(f"release binary links forbidden dependency {dep}")
            if not (dep.startswith("/usr/lib/") or dep.startswith("/System/")):
                failures.append(f"release binary links non-system dependency {dep}")
    return {
        "core_imports": core_syms,
        "adapter_imports": adapter_syms,
        "release_dylibs": dylibs,
        "archive_public_symbols": [s for s in archive_defined
                                   if s.startswith("nvmtl_native_plan_")],
    }


def main() -> int:
    failures: list[str] = []
    audit_sources(failures)
    if failures:
        for msg in failures:
            print(f"item333_native_plan_test: AUDIT FAIL: {msg}", file=sys.stderr)
        return 1

    build_root = ROOT / "build"
    build_root.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item333-native-plan-", dir=str(build_root)))
    cc = os.environ.get("CC", "cc")
    try:
        # Sanitized real-module build.
        san_bin, _ = build_tree(cc, tmp, "sanitized", sanitize=True, link_archive=False)
        env = {
            "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
            "HOME": str(tmp),
            "TMPDIR": str(tmp),
            "ASAN_OPTIONS": "detect_leaks=0",
        }
        proc_san = run([str(san_bin)], env=env)
        if proc_san.returncode != 0:
            failures.append(f"sanitized harness failed:\n{proc_san.stdout}")
        san_out = proc_san.stdout

        # Release real-archive link (the test links libnullarc_native_plan.a plus
        # the real 2I/2L capture modules).
        rel_bin, archive = build_tree(cc, tmp, "release", sanitize=False,
                                      link_archive=True)
        proc_rel = run([str(rel_bin)], env=env)
        if proc_rel.returncode != 0:
            failures.append(f"release harness failed:\n{proc_rel.stdout}")
        rel_out = proc_rel.stdout

        m_san = re.search(r"Item333 native plan: (\d+) checks, 0 failures", san_out)
        m_rel = re.search(r"Item333 native plan: (\d+) checks, 0 failures", rel_out)
        if not m_san:
            failures.append("sanitized harness did not report a clean summary")
        if not m_rel:
            failures.append("release harness did not report a clean summary")
        evidence = [ln for ln in san_out.splitlines() if ln.startswith("EVIDENCE ")]
        rel_evidence = [ln for ln in rel_out.splitlines() if ln.startswith("EVIDENCE ")]
        if len(evidence) < 3:
            failures.append("expected compute/render/multipass evidence lines")
        if evidence != rel_evidence:
            failures.append("release and sanitized evidence lines differ")
        for prefix in ("EVIDENCE item333_compute ", "EVIDENCE item333_render ",
                       "EVIDENCE item333_multipass "):
            if not any(ln.startswith(prefix) for ln in evidence):
                failures.append(f"missing evidence line {prefix!r}")

        dep = audit_dependencies(tmp, rel_bin, archive, failures)
        if failures:
            for msg in failures:
                print(f"item333_native_plan_test: FAIL: {msg}", file=sys.stderr)
            return 1
        checks = int(m_rel.group(1)) if m_rel else 0
        print(f"PASS item333_native_plan: sanitized_checks={m_san.group(1) if m_san else 0} "
              f"release_checks={checks} evidence_lines={len(evidence)} "
              f"real_archive_link=1 dependency_audit=ok")
        print(json.dumps({
            "item": 333,
            "suite": "item333-native-plan",
            "sanitized_checks": int(m_san.group(1)) if m_san else 0,
            "release_checks": checks,
            "evidence": evidence,
            "dependencies": dep,
        }, indent=2))
        return 0
    except Exception as exc:  # noqa: BLE001
        print(f"item333_native_plan_test: ERROR: {exc}", file=sys.stderr)
        return 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
