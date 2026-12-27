#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 326 strict native Metal AIR vertex-buffer VS / constant PS render capture runner.

Strictly CPU-only and hermetic:
  * audits strict compile NVSC v2 graphics metadata, the pure-C render
    pipeline/capture module, Objective-C strict render wiring/order/default
    compatibility, build/audit/Makefile/CI/doc tokens and privacy;
  * builds the ASan/UBSan C harness with an instrumented native frontend
    dlopen boundary and runs synthetic NVSC parser/capture negative/lifetime/
    bounds/order/PM4 tests without any GPU/Metal/IOKit access;
  * optionally builds the real libnullarc_air_nir.dylib from an external Mesa
    tree (release and debug when both build/build-dbg exist) and compiles the
    vertex-buffer VS / constant PS fixtures through gateway v3 -> real Mesa NIR/ACO two-stage
    ISA -> NVSC v2 -> strict render pipeline -> G1 native render package
    preparation/PM4 packet-walk capture, comparing independent release/debug
    evidence lines. No submission and no valid pixel claim.

Run with `nice -n 15 python3 -B tests/test_item326_air_render_capture.py`.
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
TEST_C = ROOT / "tests" / "test_item326_air_render_capture.c"
FORBIDDEN_H = ROOT / "tests" / "test_item318_forbidden_calls.h"
BUILD_DYLIB = ROOT / "tools/stage3_air_nir_poc/build_dylib.sh"

FORBIDDEN_IMPORT_RE = re.compile(
    r"^(?:_?)(?:dlopen|dlsym|posix_spawn[A-Za-z0-9_]*|popen|system|execve|execl|execv|fork|"
    r"vfork|LLVM[A-Za-z0-9_]*|vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*|"
    r"xlate_[A-Za-z0-9_]*|nvmtl_xlate_ready|nvmtl_translate[A-Za-z0-9_]*)$"
)
FORBIDDEN_DEP_SUBSTRINGS = (
    "libLLVM", "air-opt", "libvulkan", "vulkan", "libnvmtl_translate", "translate",
    "radeon", "Radeon", "turnip", "Turnip", "Metal", "IOKit",
)


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def run(cmd, *, env=None, cwd=ROOT, timeout=1800):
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
    print(f"test_item326_air_render_capture: FAIL: {msg}", file=sys.stderr)


def audit_sources(failures: list[str]) -> None:
    cap_h = read("src/nmplugin/nvmtl_air_render_capture.h")
    cap_c = read("src/nmplugin/nvmtl_air_render_capture.c")
    nvsc_h = read("src/nmplugin/nvmtl_air_nvsc.h")
    compile_c = read("src/nmplugin/nvmtl_air_strict_compile.c")
    gw_c = read("src/nmplugin/nvmtl_air_gateway.c")
    gw_h = read("src/nmplugin/nvmtl_air_gateway.h")
    dec_c = read("src/nmplugin/nvmtl_air_decode.c")
    dec_h = read("src/nmplugin/nvmtl_air_decode.h")
    device_m = read("src/nmplugin/NVMTLDevice.m")
    main_m = read("src/nmplugin/NVMTLObjects.m")
    libload_m = read("src/nmplugin/NVMTLLibraryLoad.m")
    objects_h = read("src/nmplugin/NVMTLObjects.h")
    build_sh = read("src/nmplugin/build.sh")
    makefile = read("Makefile")
    ci = read("tools/nullarc_offline_ci.py")
    audit_tool = read("tools/audit_native_g2_dependencies.py")
    doc = read("docs/item326-air-triangle.md")

    for tok in (
        "nvmtl_air_render_pipeline_create(",
        "nvmtl_air_render_capture_validate(",
        "nvmtl_air_render_capture_begin_pass(",
        "nvmtl_air_render_capture_draw(",
        "NVMTL_AIR_RENDER_CAPTURE_ISA_VA_VS",
        "NVMTL_AIR_RENDER_PRIM_TRIANGLE",
        "NVMTL_AIR_RENDER_ERR_CAPTURE_EMPTY",
        "has_vertex_buffer",
        "vertex_buffer_binding",
        "vertex_buffer_count",
        "vertex_required",
        "vertex-buffer",
        "degenerate",
        "pipeline preparation only",
        "never submitted",
    ):
        if tok not in cap_c and tok not in cap_h:
            failures.append(f"render capture module missing token: {tok!r}")
    for tok in (
        "nvmtl_g1_exec_encode_pass(",
        "nvmtl_g1_exec_validate_ib(",
        "nvmtl_air_nir_gfx_layout_validate(",
        "NVMTL_AIR_RENDER_ERR_DRAW_PREP",
        "NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME",
        "NVMTL_AIR_RENDER_ERR_ORDER",
        "NVMTL_AIR_RENDER_ERR_BIND_UNBOUND",
        "NVMTL_AIR_RENDER_ERR_BIND_ALIGN",
        "NVMTL_AIR_RENDER_ERR_BIND_BOUNDS",
        "NVMTL_AIR_RENDER_CAPTURE_ATTR_RING_VA",
        "aux.vs_ubo_va",
    ):
        if tok not in cap_c:
            failures.append(f"render capture source missing token: {tok!r}")
    for bad in ("nvmtl_air_decode", "nvmtl_air_gateway", "nullarc_air_gateway",
                "NVMTL_AIR_GATEWAY", "nvmtl_air_loader_strict", "nvmtl_air_strict_",
                "nvmtl_native_render_g1_runtime", "nvmtl_vk_init", "nvmtl_native_submit"):
        for label, text in (("render capture.c", cap_c), ("render capture.h", cap_h)):
            if bad in text:
                failures.append(f"{label} must not reference {bad!r}")
    for bad, pat in (
        ("dlopen", r"\bdlopen\s*\("), ("dlsym", r"\bdlsym\s*\("),
        ("posix_spawn", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
        ("popen/system", r"\b(?:popen|system)\s*\("),
        ("getenv", r"\b(?:getenv|setenv|unsetenv)\s*\("),
        ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
        ("Vulkan call", r"\b(?:vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*)\s*\("),
        ("submit call", r"\b(?:nvmtl_native_submit|nvmtl_pm4_batch_submit|nvmtl_vk_cmd_dispatch_threads)\s*\("),
        ("LLVM include", r'#\s*include\s*[<"]llvm'),
        ("Vulkan include", r'#\s*include\s*[<"]vulkan'),
        ("IOKit include", r'#\s*include\s*[<"]IOKit'),
        ("dlfcn include", r'#\s*include\s*[<"]dlfcn\.h'),
        ("spawn include", r'#\s*include\s*[<"]spawn\.h'),
    ):
        if re.search(pat, cap_c + cap_h):
            failures.append(f"render capture must not contain {bad}")
    for needle in ("libLLVM", "air-opt", "libvulkan", "libnvmtl_translate"):
        if needle in cap_c + cap_h:
            failures.append(f"render capture must not reference {needle!r}")

    for tok in ("NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO",
                "NVMTL_AIR_SEM_INST_CAST", "nv_sem_type_is_vec4f32"):
        if tok not in dec_h and tok not in dec_c:
            failures.append(f"decoder missing Item 326 token: {tok!r}")
    for tok in ("gw_guard_vertex_id_desc(", "gw_guard_vertex_vbo_ops(",
                "gw_vertex_vbo_retry_needed(", "gw_validate_vertex_vbo_step(",
                "air.vertex_id", "NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO"):
        if tok not in gw_c and tok not in gw_h:
            failures.append(f"gateway missing Item 326 token: {tok!r}")

    for tok in (
        "NVMTL_AIR_NVSC_OFF_GRAPHICS_FIELDS",
        "NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ENA",
        "NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS",
        "NVMTL_AIR_NVSC_OFF_GFX_RESERVED_END",
        "NVMTL_AIR_NVSC_GFX_FEATURE_HAS_DISCARD",
    ):
        if tok not in nvsc_h:
            failures.append(f"NVSC graphics header missing token: {tok!r}")
    for tok in ("sc_validate_graphics_layout(",
                "nvmtl_air_nir_parse_graphics_bindings(",
                "nvmtl_air_nir_gfx_layout_validate(",
                "NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ENA",
                "NVMTL_AIR_NVSC_OFF_BUFFER_BINDING",
                "vertex buffer ABI is not the direct 2-word slot"):
        if tok not in compile_c:
            failures.append(f"strict compile graphics source missing token: {tok!r}")
    for tok in ("nvmtl_air_render_capture_t *_strictRenderCapture;",
                "nvmtl_air_render_pipeline_t *_strictPipeline; BOOL _strictOnly;",
                "void *_strictMem; size_t _strictMemLen; uint32_t _strictPitch;",
                "nvmtl_air_render_capture.h"):
        if tok not in objects_h:
            failures.append(f"NVMTLObjects.h missing strict render token: {tok!r}")
    for tok in ("nvmtl_air_render_capture",
                '"$OUT/nvmtl_air_render_capture.o"'):
        if tok not in build_sh:
            failures.append(f"build.sh missing render capture token: {tok!r}")
    for rel in ("src/nmplugin/nvmtl_air_render_capture.c",
                "src/nmplugin/nvmtl_air_render_capture.h"):
        if f'"{rel}"' not in audit_tool:
            failures.append(f"dependency audit core list missing {rel}")
    for tok in ("test-item326-air-render-capture", "tests/test_item326_air_render_capture.py"):
        if tok not in makefile:
            failures.append(f"Makefile missing Item 326 token: {tok!r}")
    if "item326-air-render-capture" not in ci:
        failures.append("offline CI catalog missing item326-air-render-capture")
    if '"NVMTL_AIR_STRICT"' not in ci:
        failures.append("offline CI STRIPPED_ENV_VARS must keep NVMTL_AIR_STRICT")

    # Strict/default path and commit wiring invariants.
    for tok in ("strict AIR offline capture validated",
                "GPU submission disabled in strict mode",
                "vertex-buffer triangle geometry verified by CPU reference over decoded VS semantics only",
                "GPU pixels not claimed",
                "setVertexBuffer:",
                "nvmtl_air_render_capture_bind_buffer(_cb->_strictRenderCapture, NVMTL_AIR_RENDER_STAGE_VERTEX",
                "nvmtl_air_render_capture_draw("):
        if tok not in main_m:
            failures.append(f"production render encoder/commit missing token: {tok!r}")
    if "vertex input attributes are not supported by the guarded vertex-buffer/constant VS subset" not in device_m:
        failures.append("NVMTLDevice.m missing updated strict VS subset refusal")
    for tok in ("nvmtl_air_strict_compile_expected(",
                "nvmtl_air_to_text(",
                "NVMTL_AIR_STRICT"):
        if tok not in libload_m:
            failures.append(f"NVMTLLibraryLoad.m missing strict/default anchor: {tok!r}")
    for tok in ("nvmtl_vk_cmd_draw(&_cb->_c, (uint32_t)start, (uint32_t)count, (uint32_t)instances",
                "nvmtl_vk_cmd_dispatch_threads(&_cb->_c, &selected->_p, t, l)"):
        if tok not in main_m:
            failures.append(f"default legacy path anchor missing: {tok!r}")

    for tok in (
        "Item 326", "vertex buffer", "vertex_id", "float4", "homogeneous",
        "clip-space", "winding", "coverage", "CPU reference", "cannot prove GPU pixels",
        "NVSC", "single color attachment", "single-sample", "non-indexed", "ABI",
        "ISA", "binding", "lifetime", "bounds", "offline capture",
        "pre-submission", "hand-authored", "Apple AIR", "xcrun", "Mesa",
        "release", "debug", "ASan/UBSan", "privacy", "no GPU", "no submission",
        "strict", "fallback", "LLVM", "air-opt", "translator", "Vulkan", "RADV",
        "limitation", "not claimed", "handwritten", "bitcode",
    ):
        if tok.lower() not in doc.lower():
            failures.append(f"Item 326 doc missing token: {tok!r}")

    for rel in ("src/nmplugin/nvmtl_air_decode.h", "src/nmplugin/nvmtl_air_decode.c",
                "src/nmplugin/nvmtl_air_gateway.h", "src/nmplugin/nvmtl_air_gateway.c",
                "src/nmplugin/nvmtl_air_render_capture.h", "src/nmplugin/nvmtl_air_render_capture.c",
                "src/nmplugin/nvmtl_air_strict_compile.c", "src/nmplugin/nvmtl_air_nvsc.h",
                "tests/item326_air_fixture.h", "tests/item326_vertex_ref.h",
                "tests/item326_air_nir_frontend_stub.c",
                "tests/test_item326_air_render_capture.c",
                "tests/test_item326_air_render_capture.py",
                "tests/test_item326_objc_integration.py",
                "tests/test_item326_objc_strict_render.m",
                "docs/item326-air-triangle.md"):
        path = ROOT / rel
        if not path.is_file():
            failures.append(f"missing required file: {rel}")
            continue
        text = path.read_text(encoding="utf-8")
        for pref in ("/" + "Users" + "/", "/" + "Volumes" + "/"):
            if pref in text:
                failures.append(f"private absolute path in {rel}")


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
        tok = s.split()[-1]
        if tok.startswith("_") and len(s.split()) == 1:
            syms.add(tok)
    return syms


def audit_object(path: pathlib.Path, label: str, failures: list[str]) -> None:
    nm = shutil.which("nm") or "/usr/bin/nm"
    proc = run([nm, "-u", str(path)])
    if proc.returncode != 0:
        failures.append(f"nm -u {label} failed: {proc.stdout.strip()}")
        return
    syms = parse_nm_undefined(proc.stdout)
    for sym in sorted(syms):
        if FORBIDDEN_IMPORT_RE.match(sym):
            failures.append(f"{label} has forbidden undefined symbol: {sym}")
    if label == "render capture":
        for need in ("_nvmtl_g1_exec_encode_pass", "_nvmtl_g1_exec_validate_ib",
                     "_nvmtl_air_nir_gfx_layout_validate"):
            if need not in syms:
                failures.append(f"render capture missing expected native package/layout import {need}")
        for sym in sorted(syms):
            if re.search(r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|xlate|"
                         r"nvmtl_translate|nvmtl_air_decode|nvmtl_air_gateway|"
                         r"nvmtl_air_loader_strict|nvmtl_air_strict_compile|"
                         r"posix_spawn|popen|system|execv|fork|nvmtl_vk_init|"
                         r"nvmtl_native_submit|nvmtl_g1_runtime", sym, re.I):
                failures.append(f"render capture object has forbidden import: {sym}")
    if label == "strict compile":
        for need in ("_nvmtl_air_strict_air_to_text_expected",
                     "_nvmtl_air_nir_compile_ex", "_nvmtl_air_nir_compile_graphics_ex",
                     "_nvmtl_air_nir_parse_graphics_bindings",
                     "_nvmtl_air_nir_gfx_layout_validate"):
            if need not in syms:
                failures.append(f"strict compile object missing expected import {need}")
        if any(s.startswith("_nvmtl_air_decode") for s in syms):
            failures.append("strict compile object must not import decoder directly")
    print(f"  nm -u {label}: {len(syms)} symbols, dependency boundary clean")


def audit_deps(binary: pathlib.Path, label: str, failures: list[str]) -> None:
    ot = run(["otool", "-L", str(binary)])
    if ot.returncode != 0:
        failures.append(f"otool -L {label} failed: {ot.stdout.strip()}")
        return
    deps = []
    for line in ot.stdout.splitlines():
        m = re.match(r"^\s+(\S+)\s+\(compatibility version", line)
        if m:
            deps.append(m.group(1))
    if not deps:
        failures.append(f"otool -L {label} produced no dependencies")
    for dep in deps:
        if dep == "@rpath/libnullarc_air_nir.dylib":
            continue
        if dep.startswith("@rpath/libclang_rt."):
            continue
        if not dep.startswith(("/usr/lib/", "/System/Library/")):
            failures.append(f"unexpected {label} dependency: {dep!r}")
        for needle in FORBIDDEN_DEP_SUBSTRINGS:
            if needle in dep:
                failures.append(f"forbidden {label} dependency {dep!r} matches {needle!r}")
    print(f"  otool -L {label}: {', '.join(deps)}")


def audit_artifact_dependency_tool(path: pathlib.Path, kind: str, label: str,
                                   failures: list[str]) -> None:
    proc = run([sys.executable, "-B", "tools/audit_native_g2_dependencies.py",
                "--format", "json", "--artifact", f"{kind}={path}"])
    if proc.returncode != 0:
        failures.append(f"dependency artifact audit failed for {label}: {proc.stdout.strip()}")
        return
    try:
        data = json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        failures.append(f"dependency artifact audit JSON malformed for {label}: {exc}")
        return
    entry = data.get("artifacts", {}).get(str(path), {})
    if data.get("ok") is not True or entry.get("ok") is not True:
        failures.append(f"dependency artifact audit not clean for {label}: {entry.get('errors') or data.get('violations')}")
        return
    print(f"  dependency artifact audit {label}: clean ({kind})")


def mesa_variants() -> list[tuple[str, pathlib.Path]]:
    mesa_dir = os.environ.get("MESA_DIR", "").strip()
    mesa_build = os.environ.get("MESA_BUILD", "").strip()
    if not mesa_dir:
        return []
    base = pathlib.Path(mesa_dir)
    if mesa_build:
        return [("custom", pathlib.Path(mesa_build))]
    variants: list[tuple[str, pathlib.Path]] = []
    rel = base / "build"
    dbg = base / "build-dbg"
    if rel.is_dir():
        variants.append(("release", rel))
    if dbg.is_dir():
        variants.append(("debug", dbg))
    if not variants and rel.is_dir():
        variants.append(("release", rel))
    return variants


def main() -> int:
    failures: list[str] = []
    audit_sources(failures)
    if failures:
        for msg in failures:
            fail(msg)
        print(f"test_item326_air_render_capture: {len(failures)} audit violation(s)", file=sys.stderr)
        return 1

    build_root = ROOT / "build"
    build_root.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item326-air-render-", dir=str(build_root)))
    try:
        cc = os.environ.get("CC", "cc")
        env = {k: v for k, v in os.environ.items()
               if not k.startswith("NVMTL_") and not k.startswith("NULLARC_AIR_")
               and k not in ("RADV_PERFTEST", "ASAN_OPTIONS")}
        env["ASAN_OPTIONS"] = "detect_leaks=0"
        inc = ["-Isrc/nmplugin", "-Itests"]
        san = ["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
        warn = ["-Wall", "-Wextra", "-Werror"]

        for label, src in (("render capture", "src/nmplugin/nvmtl_air_render_capture.c"),
                           ("strict compile", "src/nmplugin/nvmtl_air_strict_compile.c")):
            obj = tmp / f"audit_{label.replace(' ', '_')}.o"
            proc = run([cc, "-std=c11", *warn, "-O2", *inc, "-c", src, "-o", str(obj)])
            if proc.returncode != 0:
                fail(f"audit {label} object build failed:\n{proc.stdout}")
                return 1
            audit_object(obj, label, failures)

        def compile_obj(label: str, src: str, extra: list[str]) -> pathlib.Path:
            obj = tmp / f"{label}.o"
            proc = run([cc, "-std=c11", *warn, *san, *inc, *extra, "-c", src, "-o", str(obj)])
            if proc.returncode != 0:
                fail(f"{label} build failed:\n{proc.stdout}")
                raise SystemExit(1)
            return obj

        gw_obj = compile_obj("gateway", "src/nmplugin/nvmtl_air_gateway.c",
                             ["-include", str(FORBIDDEN_H)])
        strict_obj = compile_obj("strict_loader", "src/nmplugin/nvmtl_air_loader_strict.c",
                                 ["-include", str(FORBIDDEN_H)])
        compile_test_obj = compile_obj("strict_compile_test", "src/nmplugin/nvmtl_air_strict_compile.c",
                                       ["-include", str(FORBIDDEN_H)])
        cap_obj = compile_obj("render_capture_test", "src/nmplugin/nvmtl_air_render_capture.c",
                              ["-include", str(FORBIDDEN_H)])
        decode_obj = compile_obj("decode", "src/nmplugin/nvmtl_air_decode.c", [])
        pm4_compute_obj = compile_obj("pm4_compute", "src/nmplugin/nvmtl_pm4_compute.c", [])
        pm4_render_obj = compile_obj("pm4_render", "src/nmplugin/nvmtl_pm4_gfx11_render.c", [])
        pm4_tex_obj = compile_obj("pm4_tex", "src/nmplugin/nvmtl_pm4_gfx11_tex.c", [])
        g1_plan_obj = compile_obj("g1_plan", "src/nmplugin/nvmtl_native_render_g1_plan.c", [])
        g1_exec_obj = compile_obj("g1_exec", "src/nmplugin/nvmtl_native_render_g1_exec.c", [])
        nload_obj = compile_obj("nload_test", "src/nmplugin/nvmtl_air_nir_loader.c",
                                ["-Ddlopen=test_dlopen", "-Ddlsym=test_dlsym"])
        test_obj = compile_obj("test_item326", "tests/test_item326_air_render_capture.c", [])

        binary = tmp / "test_item326_air_render_capture"
        link_cmd = [
            cc, "-std=c11", *san, *inc,
            str(test_obj), str(gw_obj), str(strict_obj), str(compile_test_obj),
            str(cap_obj), str(decode_obj), str(pm4_compute_obj), str(pm4_render_obj),
            str(pm4_tex_obj), str(g1_plan_obj), str(g1_exec_obj), str(nload_obj),
            "-Wl,-dead_strip", "-o", str(binary),
        ]
        proc = run(link_cmd)
        if proc.returncode != 0:
            fail(f"C harness link failed:\n{proc.stdout}")
            return 1
        audit_deps(binary, "Item 326 strict render CPU harness", failures)

        audit = run([sys.executable, "-B", "tools/audit_native_g2_dependencies.py",
                     "--format", "json"])
        if audit.returncode != 0:
            failures.append(f"dependency source audit failed: {audit.stdout.strip()}")
        else:
            try:
                data = json.loads(audit.stdout)
                if not data.get("ok"):
                    failures.append("dependency source audit not ok")
                core = data.get("standalone_core", {})
                for rel in ("src/nmplugin/nvmtl_air_gateway.c", "src/nmplugin/nvmtl_air_gateway.h",
                            "src/nmplugin/nvmtl_air_strict_compile.c",
                            "src/nmplugin/nvmtl_air_strict_compile.h",
                            "src/nmplugin/nvmtl_air_render_capture.c",
                            "src/nmplugin/nvmtl_air_render_capture.h",
                            "src/nmplugin/nvmtl_air_nvsc.h"):
                    if rel not in core or not core[rel].get("ok"):
                        failures.append(f"dependency source audit missing/not clean: {rel}")
            except json.JSONDecodeError as exc:
                failures.append(f"dependency source audit JSON malformed: {exc}")

        variants = mesa_variants()
        if not variants:
            test_root = tmp / "hermetic-root"
            test_root.mkdir()
            benv = dict(env)
            benv["PATH"] = "/usr/bin:/bin:/usr/sbin:/sbin"
            benv["HOME"] = str(tmp)
            benv["TMPDIR"] = str(tmp)
            proc = run([str(binary), str(test_root)], env=benv)
            if proc.returncode != 0:
                fail(f"hermetic C harness failed:\n{proc.stdout}")
                return 1
            print(proc.stdout.strip())
            if "SKIP real Mesa frontend compile" not in proc.stdout:
                fail("hermetic run unexpectedly did not skip frontend")
            if failures:
                for f in failures:
                    fail(f)
                return 1
            print("test_item326_air_render_capture: OK (hermetic decoded-vs-reference geometry "
                  "homogeneous/winding/coverage + unsupported-semantics/cache negatives + "
                  "synthetic NVSC vertex-buffer capture ABI/ISA/bindings/lifetime/bounds/order "
                  "+ G1 native render package preparation/PM4 packet walk; CPU reference only, "
                  "cannot prove GPU pixels; frontend compile skipped: set MESA_DIR/MESA_BUILD "
                  "to enable real Mesa release/debug parity; strictly offline, no GPU submission)")
            return 0

        evidence_by_variant: dict[str, list[str]] = {}
        counts: dict[str, int] = {}
        for label, mesa_build in variants:
            vdir = tmp / f"dylib-{label}"
            vdir.mkdir(parents=True, exist_ok=True)
            dylib = vdir / "libnullarc_air_nir.dylib"
            genv = dict(env)
            genv["MESA_DIR"] = os.environ.get("MESA_DIR", "").strip()
            genv["MESA_BUILD"] = str(mesa_build)
            genv["TMPDIR"] = str(tmp)
            proc = run(["sh", str(BUILD_DYLIB), str(dylib)], env=genv)
            if proc.returncode != 0 or not dylib.is_file():
                fail(f"could not build libnullarc_air_nir.dylib for {label} ({mesa_build}):\n{proc.stdout}")
                return 1
            audit_deps(dylib, f"native frontend dylib ({label})", failures)
            audit_artifact_dependency_tool(dylib, "dylib", f"native frontend dylib ({label})", failures)
            test_root = tmp / f"run-{label}"
            test_root.mkdir()
            benv = dict(env)
            benv["PATH"] = "/usr/bin:/bin:/usr/sbin:/sbin"
            benv["HOME"] = str(tmp)
            benv["TMPDIR"] = str(tmp)
            proc = run([str(binary), str(test_root), str(dylib)], env=benv)
            if proc.returncode != 0:
                fail(f"C harness failed with Mesa {label}:\n{proc.stdout}")
                return 1
            if "SKIP real Mesa frontend compile" in proc.stdout:
                fail(f"frontend compile skipped despite Mesa {label}")
                return 1
            ev = [ln for ln in proc.stdout.splitlines() if ln.startswith("EVIDENCE item326_")]
            if not ev:
                fail(f"Mesa {label} produced no evidence lines:\n{proc.stdout}")
                return 1
            evidence_by_variant[label] = ev
            m = re.search(r"OK \((\d+) checks", proc.stdout)
            if not m:
                fail(f"Mesa {label} did not report OK checks:\n{proc.stdout}")
                return 1
            counts[label] = int(m.group(1))
            print(f"  Mesa {label}: OK; {len(ev)} evidence lines")
            for ln in ev:
                print("  " + ln)

        if len(evidence_by_variant) > 1:
            keys = list(evidence_by_variant)
            base = evidence_by_variant[keys[0]]
            for k in keys[1:]:
                if evidence_by_variant[k] != base:
                    failures.append(f"Mesa release/debug evidence mismatch: {keys[0]} vs {k}")
        if failures:
            for f in failures:
                fail(f)
            return 1
        print("test_item326_air_render_capture: OK (real Mesa release/debug two-stage "
              "NIR/ACO vertex-buffer VS / constant PS ISA/ABI/binding + G1 native render "
              "package preparation/PM4 packet walk, release/debug evidence identical; "
              "decoded-vs-reference homogeneous/winding/coverage checks are CPU-only and "
              "cannot prove GPU pixels; strictly offline, no GPU submission)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
