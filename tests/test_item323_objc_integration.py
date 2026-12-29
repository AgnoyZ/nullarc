#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 323 macOS CPU-only production Objective-C integration runner.

Builds the real NVMTLDevice.m umbrella translation unit and links
tests/test_item323_objc_strict_compute.m against it, then executes the actual
production Objective-C methods in strict NVMTL_AIR_STRICT=1 mode:
newLibraryWithData:error:, newFunctionWithName:, compute PSO creation (function
and descriptor entries), newBufferWithBytes/length, newCommandQueue,
commandBuffer, computeCommandEncoder, setComputePipelineState, setBuffer,
dispatchThreadgroups/dispatchThreads, endEncoding, addScheduledHandler/
addCompletedHandler and commit.

Isolation is limited to hardware and external dependency boundaries: no
NVMTLDevice init, no Metal GPU/IOKit device, no Vulkan/RADV, and the external
native compiler dylib is either the real Mesa-built libnullarc_air_nir.dylib
(when MESA_DIR/MESA_BUILD or ITEM323_NIR_DYLIB is supplied) or a clearly
labelled deterministic test double of the narrow Compute ABI boundary. Dynamic
loader / subprocess edges are instrumented at link/compile time to prove strict
mode never loads LLVM, air-opt, the legacy translator or Vulkan/RADV and never
submits GPU work.

Run with `nice -n 15 python3 -B tests/test_item323_objc_integration.py`.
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
TEST_M = ROOT / "tests" / "test_item323_objc_strict_compute.m"
FORBIDDEN_H = ROOT / "tests" / "test_item323_objc_forbidden.h"
STUB_C = ROOT / "tests" / "item323_air_nir_frontend_stub.c"
BUILD_DYLIB = ROOT / "tools/stage3_air_nir_poc/build_dylib.sh"
SRC = ROOT / "src" / "nmplugin"

FORBIDDEN_SYMBOL_RE = re.compile(
    r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|nvmtl_translate|xlate_|air-opt"
)
FORBIDDEN_DEP_SUBSTRINGS = (
    "libLLVM", "air-opt", "libvulkan", "vulkan", "libnvmtl_translate",
    "radeon", "Radeon", "turnip", "Turnip",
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
    print(f"test_item323_objc_integration: FAIL: {msg}", file=sys.stderr)


def vulkan_headers_dir():
    cands = [os.environ.get("VULKAN_HEADERS"), os.environ.get("VULKAN_HEADERS_INCLUDE")]
    try:
        cands.append(str(pathlib.Path.home() / "gpu" / "Vulkan-Headers" / "include"))
    except RuntimeError:
        pass
    for c in cands:
        if c and (pathlib.Path(c) / "vulkan" / "vulkan_core.h").is_file():
            return pathlib.Path(c)
    return None


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith("NVMTL_") and not k.startswith("NULLARC_AIR_")
           and k not in ("AIR_NIR_DUMP_NIR", "AIR_SCAN_VERBOSE", "AIR_PERFTEST",
                         "RADV_PERFTEST", "ASAN_OPTIONS")}
    if extra:
        env.update(extra)
    return env


def audit_sources(failures: list[str]) -> None:
    test_m = read("tests/test_item323_objc_strict_compute.m")
    for tok in (
        "newLibraryWithData:",
        "newFunctionWithName:",
        "newComputePipelineStateWithFunction:",
        "newComputePipelineStateWithDescriptor:",
        "newCommandQueue",
        "commandBuffer",
        "computeCommandEncoder",
        "setComputePipelineState:",
        "setBuffer:",
        "dispatchThreadgroups:",
        "dispatchThreads:",
        "endEncoding",
        "commit",
        "addCompletedHandler:",
        "addScheduledHandler:",
        "waitUntilCompleted",
        "strict AIR offline capture validated",
        "GPU submission disabled in strict mode",
        "operation after endEncoding is refused",
        "dispatch buffer bounds exceeded",
        "required buffer unbound",
        "binding offset misaligned",
        "requires a strict native NVSC compute pipeline state",
        "item319_add_one",
        "item319_add_two_buffers",
        "check_no_forbidden_runtime",
        "libnullarc_air_nir.dylib",
    ):
        if tok not in test_m:
            failures.append(f"ObjC integration test missing token: {tok!r}")
    fh = read("tests/test_item323_objc_forbidden.h")
    for tok in ("item323_dlopen", "item323_dlsym", "item323_posix_spawn",
                "#define dlopen item323_dlopen", "#define dlsym item323_dlsym",
                "#define posix_spawn item323_posix_spawn"):
        if tok not in fh:
            failures.append(f"ObjC forbidden header missing token: {tok!r}")
    main_m = read("src/nmplugin/NVMTLObjects.m")
    for tok in ("_strictEnded = YES;", "operation after endEncoding is refused",
                "[self nvmtlMarkScheduled];",
                "GPU submission disabled in strict mode"):
        if tok not in main_m:
            failures.append(f"production strict ObjC source missing token: {tok!r}")
    doc = read("docs/item323-air-compute-capture.md")
    for tok in ("Objective-C integration", "test_item323_objc_integration.py",
                "test double", "dispatchThreadgroups", "endEncoding", "addScheduledHandler",
                "operation after endEncoding"):
        if tok.lower() not in doc.lower():
            failures.append(f"Item 323 doc missing ObjC integration token: {tok!r}")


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


def audit_production_object(path: pathlib.Path, label: str, failures: list[str],
                            require_spawn: bool = True) -> None:
    nm = shutil.which("nm") or "/usr/bin/nm"
    proc = run([nm, "-u", str(path)])
    if proc.returncode != 0:
        failures.append(f"nm -u {label} failed: {proc.stdout.strip()}")
        return
    syms = parse_nm_undefined(proc.stdout)
    needs = ["_item323_dlopen", "_item323_dlsym"]
    if require_spawn:
        needs.append("_item323_posix_spawn")
    for need in needs:
        if need not in syms:
            failures.append(f"{label} not instrumented: missing {need}")
    for direct in ("_dlopen", "_dlsym", "_posix_spawn", "_posix_spawnp"):
        if direct in syms:
            failures.append(f"{label} still imports direct dynamic/subprocess symbol {direct}")
    for sym in sorted(syms):
        if FORBIDDEN_SYMBOL_RE.search(sym):
            failures.append(f"{label} imports forbidden symbol: {sym}")
    print(f"  nm -u {label}: {len(syms)} symbols; instrumented dlopen/dlsym/spawn only, no fallback imports")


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
        if dep.startswith("@rpath/libclang_rt."):
            continue
        if not dep.startswith(("/usr/lib/", "/System/Library/")):
            failures.append(f"unexpected {label} dependency: {dep!r}")
        for needle in FORBIDDEN_DEP_SUBSTRINGS:
            if needle in dep:
                failures.append(f"forbidden {label} dependency {dep!r} matches {needle!r}")
    print(f"  otool -L {label}: {', '.join(deps)}")


def build_plugin_objects(objdir: pathlib.Path, vk: pathlib.Path, cc: str) -> list[pathlib.Path]:
    env = clean_env({"OUT": str(objdir), "DRIVER_OUT": str(objdir / "NVMTLDriver.test.new")})
    proc = run(["sh", str(SRC / "build.sh"), str(vk)], env=env)
    if proc.returncode != 0:
        raise RuntimeError(f"build.sh failed:\n{proc.stdout}")
    objs = sorted(objdir.glob("*.o"))
    # Exclude the uninstrumented native loader; the runner compiles an instrumented replacement.
    return [p for p in objs if p.name != "nvmtl_air_nir_loader.o"]


def build_frontend_double(tmp: pathlib.Path, cc: str) -> tuple[pathlib.Path, str]:
    d = tmp / "dylib-double"
    d.mkdir(parents=True, exist_ok=True)
    out = d / "libnullarc_air_nir.dylib"
    proc = run([cc, "-std=c11", "-O1", "-fvisibility=hidden", "-Isrc/nmplugin",
                "-dynamiclib", str(STUB_C), "-o", str(out)])
    if proc.returncode != 0:
        raise RuntimeError(f"could not build frontend test double:\n{proc.stdout}")
    return out, "double"


def build_real_frontend(tmp: pathlib.Path, env: dict[str, str]) -> tuple[pathlib.Path, str]:
    explicit = os.environ.get("ITEM323_NIR_DYLIB", "").strip()
    if explicit:
        src = pathlib.Path(explicit)
        if not src.is_file():
            raise RuntimeError(f"ITEM323_NIR_DYLIB does not exist: {explicit}")
        d = tmp / "dylib-explicit"
        d.mkdir(parents=True, exist_ok=True)
        out = d / "libnullarc_air_nir.dylib"
        shutil.copy2(src, out)
        return out, "real"
    mesa_dir = os.environ.get("MESA_DIR", "").strip()
    if not mesa_dir:
        return None, ""
    mesa_build = os.environ.get("MESA_BUILD", "").strip() or str(pathlib.Path(mesa_dir) / "build")
    d = tmp / "dylib-real"
    d.mkdir(parents=True, exist_ok=True)
    out = d / "libnullarc_air_nir.dylib"
    genv = dict(env)
    genv["MESA_DIR"] = mesa_dir
    genv["MESA_BUILD"] = mesa_build
    proc = run(["sh", str(BUILD_DYLIB), str(out)], env=genv)
    if proc.returncode != 0 or not out.is_file():
        raise RuntimeError(f"could not build real libnullarc_air_nir.dylib:\n{proc.stdout}")
    return out, "real"


def main() -> int:
    failures: list[str] = []
    audit_sources(failures)
    if failures:
        for m in failures:
            fail(m)
        print(f"test_item323_objc_integration: {len(failures)} audit violation(s)", file=sys.stderr)
        return 1
    vk = vulkan_headers_dir()
    if vk is None:
        print("test_item323_objc_integration: SKIP (Vulkan headers not found; set VULKAN_HEADERS)")
        return 0
    build_root = ROOT / "build"
    build_root.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item323-objc-", dir=str(build_root)))
    try:
        cc = os.environ.get("CC", "clang")
        env = clean_env()
        objdir = tmp / "plugin_obj"
        objdir.mkdir()
        print("  building production NVMTLDevice.m umbrella objects (build.sh)...")
        objs = build_plugin_objects(objdir, vk, cc)

        # Instrumented native frontend loader replacement.
        loader_obj = tmp / "nvmtl_air_nir_loader_instrumented.o"
        proc = run([cc, "-std=c11", "-arch", "x86_64", "-Wall", "-Wextra", "-Werror", "-O1",
                    "-Isrc/nmplugin", "-include", str(FORBIDDEN_H),
                    "-DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL", "-DNVMTL_NATIVE_ISA_CACHE_EXTERNAL",
                    "-DNVMTL_AIR_NIR_GFX_LAYOUT_EXTERNAL", "-DNVMTL_AIR_NIR_FC_ENCODE_EXTERNAL",
                    "-c", "src/nmplugin/nvmtl_air_nir_loader.c", "-o", str(loader_obj)])
        if proc.returncode != 0:
            fail(f"instrumented native loader build failed:\n{proc.stdout}")
            return 1

        # Production ObjC umbrella compiled with the external-boundary instrumentation header.
        dev_obj = tmp / "NVMTLDevice_instrumented.o"
        proc = run([cc, "-arch", "x86_64", "-fobjc-arc", "-O1", "-Wno-protocol",
                    "-Wno-incomplete-implementation", "-Wno-deprecated-declarations",
                    "-include", str(FORBIDDEN_H), f"-I{vk}", "-Isrc/nmplugin",
                    "-c", "src/nmplugin/NVMTLDevice.m", "-o", str(dev_obj)])
        if proc.returncode != 0:
            fail(f"instrumented production NVMTLDevice.m build failed:\n{proc.stdout}")
            return 1
        audit_production_object(dev_obj, "production NVMTLDevice.m object", failures)
        audit_production_object(loader_obj, "instrumented native loader object", failures,
                                require_spawn=False)

        test_obj = tmp / "test_item323_objc_strict_compute.o"
        proc = run([cc, "-arch", "x86_64", "-fobjc-arc", "-O1", "-Wno-protocol",
                    "-Wno-incomplete-implementation", "-Wno-deprecated-declarations",
                    "-Wno-unused-function", f"-I{vk}", "-Isrc/nmplugin", "-Itests",
                    "-c", str(TEST_M), "-o", str(test_obj)])
        if proc.returncode != 0:
            fail(f"ObjC integration test object build failed:\n{proc.stdout}")
            return 1

        binary = tmp / "test_item323_objc_strict_compute"
        long_cmd = [cc, "-arch", "x86_64", str(test_obj), str(dev_obj), str(loader_obj)]
        long_cmd += [str(SRC / "nvmtl_native_objc_bridge.c"), str(SRC / "nvmtl_native_resource_bridge.c"), str(SRC / "nvmtl_native_submit_bridge.c")]
        long_cmd += [str(o) for o in objs]
        long_cmd += ["-framework", "CoreFoundation", "-framework", "Foundation",
                     "-framework", "IOKit", "-framework", "IOSurface", "-framework", "Metal",
                     "-lc++", "-o", str(binary)]
        proc = run(long_cmd)
        if proc.returncode != 0:
            fail(f"ObjC integration link failed:\n{proc.stdout}")
            return 1
        audit_deps(binary, "Item 323 ObjC production integration binary", failures)

        modes: list[tuple[str, pathlib.Path]] = []
        try:
            real_dylib, real_mode = build_real_frontend(tmp, env)
        except RuntimeError as exc:
            fail(str(exc))
            return 1
        if real_dylib is not None:
            modes.append((real_mode, real_dylib))
        else:
            try:
                dd, dm = build_frontend_double(tmp, cc)
                modes.append((dm, dd))
            except RuntimeError as exc:
                fail(str(exc))
                return 1
        # When a real frontend is available, also run the deterministic double
        # path in a separate process so both boundary modes are covered; CI
        # without external Mesa exercises the double deterministically.
        if real_dylib is not None:
            try:
                dd, dm = build_frontend_double(tmp, cc)
                modes.append((dm, dd))
            except RuntimeError as exc:
                fail(str(exc))
                return 1

        for mode, dylib in modes:
            run_root = tmp / f"run-{mode}"
            run_root.mkdir()
            benv = clean_env({
                "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
                "HOME": str(tmp),
                "TMPDIR": str(tmp),
                "NVMTL_LOG_PATH": str(run_root / "nvmtl.log"),
            })
            proc = run([str(binary), str(run_root), str(dylib), mode], env=benv)
            if proc.returncode != 0:
                fail(f"ObjC integration failed (mode={mode}):\n{proc.stdout}")
                return 1
            if f"test_item323_objc_strict_compute: PASS" not in proc.stdout:
                fail(f"ObjC integration missing PASS line (mode={mode}):\n{proc.stdout}")
                return 1
            ev = [ln for ln in proc.stdout.splitlines() if ln.startswith("EVIDENCE_OBJC ")]
            if not ev:
                fail(f"ObjC integration produced no EVIDENCE_OBJC line (mode={mode}):\n{proc.stdout}")
                return 1
            for ln in proc.stdout.splitlines():
                if ln.startswith("test_item323_objc_strict_compute:") or ln.startswith("EVIDENCE_OBJC"):
                    print("  " + ln)
            # Log-level fallback proof: strict path must carry the expected
            # validation/refusal lines and never contain legacy translator load.
            log_text = ""
            logp = run_root / "nvmtl.log"
            if logp.is_file():
                log_text = logp.read_text(encoding="utf-8", errors="replace")
            for bad in ("dlopen(libnvmtl_translate", "libLLVM", "air-opt:",
                        "strict AIR mode active - legacy translator dlopen refused",
                        "dlopen(/Library/GPUBundles/nvmtl/libvulkan"):
                if bad in log_text and "refused" not in bad:
                    failures.append(f"mode={mode} production log shows forbidden fallback token {bad!r}")
            if not re.search(r"strict AIR decode item319_add_one kernel", log_text):
                failures.append(f"mode={mode} production log missing strict gateway decode line")
            if not re.search(r"strict AIR compute encoder refused: strict compute dispatch refused: no strict NVSC compute pipeline set", log_text):
                failures.append(f"mode={mode} production log missing strict encoder refusal line")

        if failures:
            for m in failures:
                fail(m)
            return 1
        print(f"test_item323_objc_integration: OK (production Objective-C library load/function/"
              f"compute PSO/encoder binding+dispatch/endEncoding/commit executed CPU-only; "
              f"modes={','.join(m for m, _ in modes)}; strict refusals/callbacks/lifetime/order "
              f"verified; no LLVM/air-opt/translator/Vulkan/RADV fallback or GPU submission)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
