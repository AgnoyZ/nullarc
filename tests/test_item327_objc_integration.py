#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 327 macOS CPU-only production Objective-C interpolated-color render integration runner.

Builds the real NVMTLDevice.m umbrella translation unit and links
tests/test_item327_objc_strict_render.m against it, then executes the actual
production Objective-C methods in strict NVMTL_AIR_STRICT=1 mode:
newLibraryWithData:error:, newFunctionWithName:, interpolated-color render
PSO creation, interface-mismatch PSO refusal, newTextureWithDescriptor:
(strict host-backed single-sample 2D color target), newBufferWithLength:
(strict host 96-byte interleaved vertex buffer), newCommandQueue,
commandBuffer, renderCommandEncoderWithDescriptor:, setRenderPipelineState,
setVertexBuffer (Metal binding 1), setViewport/setScissorRect,
drawPrimitives:..., endEncoding, addScheduledHandler/addCompletedHandler and
commit. The CPU reference verifies homogeneous/winding/coverage and
perspective-correct barycentric color interpolation over decoded VS/PS
semantics only; it can never prove GPU pixels.

Isolation is limited to hardware and external dependency boundaries: no device
init, no Metal GPU/IOKit, no Vulkan/RADV, no GPU submission. The external native
compiler dylib is either the real Mesa-built libnullarc_air_nir.dylib (when
MESA_DIR/MESA_BUILD or ITEM327_NIR_DYLIB is supplied) or a clearly labelled
deterministic Graphics ABI v2 test double. Dynamic loader / subprocess edges
are instrumented and loaded images are audited to prove strict mode never
loads/links/calls LLVM, air-opt, metal2vulkan, Vulkan/Turnip, the legacy
translator or a GPU submission path.

Run with `nice -n 15 python3 -B tests/test_item327_objc_integration.py`.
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
TEST_M = ROOT / "tests" / "test_item327_objc_strict_render.m"
FORBIDDEN_H = ROOT / "tests" / "test_item323_objc_forbidden.h"
STUB_C = ROOT / "tests" / "item327_air_nir_frontend_stub.c"
BUILD_DYLIB = ROOT / "tools/stage3_air_nir_poc/build_dylib.sh"
ZERO_DEP_AUDIT = ROOT / "tools" / "audit_strict_air_zero_deps.py"
SRC = ROOT / "src" / "nmplugin"

FORBIDDEN_SYMBOL_RE = re.compile(
    r"LLVM|vk[A-Z]|vulkan|Vulkan|radeon|Radeon|turnip|Turnip|nvmtl_translate|"
    r"xlate_|air-opt|metal2vulkan"
)
FORBIDDEN_DEP_SUBSTRINGS = (
    "libLLVM", "air-opt", "libvulkan", "vulkan", "libnvmtl_translate",
    "radeon", "Radeon", "turnip", "Turnip", "metal2vulkan",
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
    print(f"test_item327_objc_integration: FAIL: {msg}", file=sys.stderr)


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
    test_m = read("tests/test_item327_objc_strict_render.m")
    for tok in (
        "newLibraryWithData:",
        "newFunctionWithName:",
        "newRenderPipelineStateWithDescriptor:",
        "options:MTLPipelineOptionNone",
        "newTextureWithDescriptor:",
        "newCommandQueue",
        "commandBuffer",
        "renderCommandEncoderWithDescriptor:",
        "setRenderPipelineState:",
        "setVertexBuffer:",
        "setViewport:",
        "setScissorRect:",
        "drawPrimitives:",
        "drawIndexedPrimitives:",
        "endEncoding",
        "commit",
        "addCompletedHandler:",
        "addScheduledHandler:",
        "waitUntilCompleted",
        "strict AIR offline capture validated",
        "GPU submission disabled in strict mode",
        "interpolated vertex-color triangle geometry verified by CPU barycentric reference over decoded VS/PS semantics only",
        "GPU pixels not claimed",
        "item327_vs_interp",
        "item327_ps_interp",
        "item327_ps_legacy",
        "strict AIR render pipeline refused",
        "stage interface",
        "cpu_reference_only=1",
        "gpu_pixels_not_proven=1",
        "EVIDENCE_OBJC_DEPS",
        "forbidden_images=%u",
        "vkcreateinstance_absent=1",
        "check_no_forbidden_runtime",
        "libnullarc_air_nir.dylib",
        "metal2vulkan",
    ):
        if tok not in test_m:
            failures.append(f"ObjC render integration test missing token: {tok!r}")
    fh = read("tests/test_item323_objc_forbidden.h")
    for tok in ("item323_dlopen", "item323_dlsym", "item323_posix_spawn",
                "#define dlopen item323_dlopen", "#define dlsym item323_dlsym",
                "#define posix_spawn item323_posix_spawn"):
        if tok not in fh:
            failures.append(f"ObjC forbidden header missing token: {tok!r}")

    cap_c = read("src/nmplugin/nvmtl_air_render_capture.c")
    cap_h = read("src/nmplugin/nvmtl_air_render_capture.h")
    compile_c = read("src/nmplugin/nvmtl_air_strict_compile.c")
    objects_h = read("src/nmplugin/NVMTLObjects.h")
    main_m = read("src/nmplugin/NVMTLObjects.m")
    makefile = read("Makefile")
    ci = read("tools/nullarc_offline_ci.py")
    audit_tool = read("tools/audit_native_g2_dependencies.py")
    doc = read("docs/item327-air-interpolation.md")
    for tok in (
        "nvmtl_air_render_pipeline_create(", "nvmtl_air_render_capture_draw(",
        "nvmtl_air_render_capture_validate(", "NVMTL_AIR_RENDER_CAPTURE_ATTR_RING_VA",
        "NVMTL_AIR_RENDER_ERR_DRAW_PREP", "NVMTL_AIR_RENDER_ERR_BIND_UNBOUND",
        "NVMTL_AIR_RENDER_ERR_BIND_ALIGN", "NVMTL_AIR_RENDER_ERR_BIND_BOUNDS",
        "nvmtl_g1_exec_encode_pass(", "nvmtl_g1_exec_validate_ib(",
        "nvmtl_air_nir_gfx_layout_validate(", "aux.vs_ubo_va", "ps_input_cntl",
        "scratch_bytes_per_wave", "never submitted",
    ):
        if tok not in cap_c and tok not in cap_h:
            failures.append(f"render capture module missing token: {tok!r}")
    for bad, pat in (
        ("dlopen", r"\bdlopen\s*\("), ("dlsym", r"\bdlsym\s*\("),
        ("posix_spawn", r"\bposix_spawn[A-Za-z0-9_]*\s*\("),
        ("popen/system", r"\b(?:popen|system)\s*\("),
        ("LLVM call", r"\bLLVM[A-Za-z0-9_]*\s*\("),
        ("Vulkan call", r"\b(?:vk[A-Z][A-Za-z0-9_]*|nvmtl_vk_[A-Za-z0-9_]*)\s*\("),
        ("metal2vulkan", r"metal2vulkan"),
        ("LLVM include", r'#\s*include\s*[<"]llvm'),
        ("Vulkan include", r'#\s*include\s*[<"]vulkan'),
    ):
        if re.search(pat, cap_c + cap_h):
            failures.append(f"render capture must not contain {bad}")
    for tok in ("strict graphics interpolated vertex stage", "interpolated fragment input",
                "spi_ps_input_cntl[0]", "NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ENA",
                "NVMTL_AIR_NIR_ERR_LAYOUT"):
        if tok not in compile_c:
            failures.append(f"strict compile source missing Item 327 token: {tok!r}")
    for tok in (
        "nvmtl_air_render_capture_t *_strictRenderCapture;",
        "nvmtl_air_render_pipeline_t *_strictPipeline; BOOL _strictOnly;",
        "void *_strictMem; size_t _strictMemLen; uint32_t _strictPitch;",
        "nvmtl_air_render_capture.h",
        "BOOL _strictEnded;",
    ):
        if tok not in objects_h:
            failures.append(f"NVMTLObjects.h missing strict render token: {tok!r}")
    for tok in ("interpolated vertex-color triangle geometry verified by CPU barycentric reference over decoded VS/PS semantics only",
                "dr.pipeline.vs.vs_param_exports == 1u",
                "GPU pixels not claimed",
                "GPU submission disabled in strict mode",
                "strict AIR offline capture validated",
                "nvmtl_air_render_capture_set_pipeline(_cb->_strictRenderCapture",
                "nvmtl_air_render_capture_bind_buffer(_cb->_strictRenderCapture",
                "nvmtl_air_render_capture_draw(_cb->_strictRenderCapture",
                "nvmtl_air_render_capture_end(_cb->_strictRenderCapture"):
        if tok not in main_m:
            failures.append(f"production encoder/commit missing Item 327 token: {tok!r}")
    for tok in ("nvmtl_air_render_capture", '"$OUT/nvmtl_air_render_capture.o"',
                'nvmtl_air_strict_compile.o', 'nvmtl_air_gateway.o'):
        if tok not in read("src/nmplugin/build.sh"):
            failures.append(f"build.sh missing token: {tok!r}")
    for rel in ("src/nmplugin/nvmtl_air_render_capture.c",
                "src/nmplugin/nvmtl_air_render_capture.h"):
        if f'"{rel}"' not in audit_tool:
            failures.append(f"dependency audit core list missing {rel}")
    for tok in ("test-item327-objc-integration", "tests/test_item327_objc_integration.py",
                "test-item327-air-render-capture", "audit-strict-air-zero-deps"):
        if tok not in makefile:
            failures.append(f"Makefile missing Item 327 token: {tok!r}")
    if "item327-air-objc-integration" not in ci or "item327-air-render-capture" not in ci:
        failures.append("offline CI catalog missing Item 327 suites")
    for tok in (
        "Item 327", "interpolated", "barycentric", "perspective", "float4", "float4x2",
        "air.fragment_input", "strict", "hand-authored", "Apple AIR", "xcrun", "Mesa",
        "release", "debug", "ASan/UBSan", "privacy", "no GPU", "no submission",
        "LLVM", "air-opt", "translator", "Vulkan", "RADV", "metal2vulkan", "Turnip",
        "zero-dependency", "limitation", "not claimed", "GPU pixels", "handwritten", "bitcode",
    ):
        if tok.lower() not in doc.lower():
            failures.append(f"Item 327 doc missing token: {tok!r}")
    for rel in ("tests/item327_air_fixture.h", "tests/item327_interpolation_ref.h",
                "tests/item327_air_nir_frontend_stub.c",
                "tests/test_item327_air_render_capture.c", "tests/test_item327_air_render_capture.py",
                "tests/test_item327_objc_strict_render.m", "tests/test_item327_objc_integration.py",
                "tools/audit_strict_air_zero_deps.py", "docs/item327-air-interpolation.md"):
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


def audit_zero_deps(artifacts: list[tuple[str, pathlib.Path]], failures: list[str],
                    label: str) -> dict:
    cmd = [sys.executable, "-B", str(ZERO_DEP_AUDIT), "--format", "json"]
    for kind, path in artifacts:
        cmd += ["--artifact", f"{kind}={path}"]
    proc = run(cmd)
    if proc.returncode != 0:
        failures.append(f"zero-dependency audit failed for {label}: {proc.stdout.strip()[:800]}")
        return {}
    try:
        data = json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        failures.append(f"zero-dependency audit JSON malformed for {label}: {exc}")
        return {}
    if data.get("ok") is not True:
        failures.append(f"zero-dependency audit not clean for {label}")
    src = data.get("source", {})
    if not src.get("strict_path_zero_dependency_claim"):
        failures.append(f"zero-dependency strict-path claim false ({label})")
    if not src.get("legacy_shared_bundle_anchors", {}).get("present"):
        failures.append(f"zero-dependency audit failed to report shared bundle legacy anchors ({label})")
    for path_str, entry in data.get("artifacts", {}).items():
        if not entry.get("ok"):
            failures.append(f"zero-dependency artifact not clean: {path_str}: {entry.get('errors')}")
    print(f"  zero-dependency audit {label}: tiers={sorted(data.get('tiers', {}).keys())}; "
          f"strict-path clean={src.get('strict_path_zero_dependency_claim')}; "
          f"shared-bundle legacy anchors reported={src.get('legacy_shared_bundle_anchors', {}).get('present')}; "
          f"bundle-wide zero-anchor claim={src.get('shared_bundle_bundle_wide_zero_anchor_claim')}")
    return data


def build_plugin_objects(objdir: pathlib.Path, vk: pathlib.Path, cc: str) -> tuple[list[pathlib.Path], pathlib.Path]:
    env = clean_env({"OUT": str(objdir), "DRIVER_OUT": str(objdir / "NVMTLDriver.test.new")})
    proc = run(["sh", str(SRC / "build.sh"), str(vk)], env=env)
    if proc.returncode != 0:
        raise RuntimeError(f"build.sh failed:\n{proc.stdout}")
    objs = sorted(objdir.glob("*.o"))
    bundle = objdir / "NVMTLDriver.test.new"
    return [p for p in objs if p.name != "nvmtl_air_nir_loader.o"], bundle


def build_frontend_double(tmp: pathlib.Path, cc: str) -> tuple[pathlib.Path, str]:
    d = tmp / "dylib-double"
    d.mkdir(parents=True, exist_ok=True)
    out = d / "libnullarc_air_nir.dylib"
    proc = run([cc, "-std=c11", "-arch", "x86_64", "-O1", "-fvisibility=hidden",
                "-install_name", "@rpath/libnullarc_air_nir.dylib",
                "-Isrc/nmplugin", "-dynamiclib", str(STUB_C), "-o", str(out)])
    if proc.returncode != 0:
        raise RuntimeError(f"could not build frontend test double:\n{proc.stdout}")
    return out, "double"


def build_real_frontends(tmp: pathlib.Path, env: dict[str, str]) -> list[tuple[str, pathlib.Path]]:
    explicit = os.environ.get("ITEM327_NIR_DYLIB", "").strip()
    if explicit:
        src = pathlib.Path(explicit)
        if not src.is_file():
            raise RuntimeError(f"ITEM327_NIR_DYLIB does not exist: {explicit}")
        d = tmp / "dylib-explicit"
        d.mkdir(parents=True, exist_ok=True)
        out = d / "libnullarc_air_nir.dylib"
        shutil.copy2(src, out)
        return [("real", out)]
    mesa_dir = os.environ.get("MESA_DIR", "").strip()
    if not mesa_dir:
        return []
    mesa_build = os.environ.get("MESA_BUILD", "").strip()
    variants: list[tuple[str, pathlib.Path]] = []
    if mesa_build:
        variants.append(("real", pathlib.Path(mesa_build)))
    else:
        base = pathlib.Path(mesa_dir)
        if (base / "build").is_dir():
            variants.append(("real-release", base / "build"))
        if (base / "build-dbg").is_dir():
            variants.append(("real-debug", base / "build-dbg"))
        if not variants and (base / "build").is_dir():
            variants.append(("real", base / "build"))
    out_list: list[tuple[str, pathlib.Path]] = []
    for label, build in variants:
        d = tmp / f"dylib-{label}"
        d.mkdir(parents=True, exist_ok=True)
        out = d / "libnullarc_air_nir.dylib"
        genv = dict(env)
        genv["MESA_DIR"] = mesa_dir
        genv["MESA_BUILD"] = str(build)
        proc = run(["sh", str(BUILD_DYLIB), str(out)], env=genv)
        if proc.returncode != 0 or not out.is_file():
            raise RuntimeError(f"could not build real libnullarc_air_nir.dylib ({label}):\n{proc.stdout}")
        out_list.append((label, out))
    return out_list


def main() -> int:
    asan = sys.argv[1:] == ["--asan"]
    if sys.argv[1:] and not asan:
        fail("usage: test_item327_objc_integration.py [--asan]")
        return 2
    sanitizer = ["-fsanitize=address", "-fno-omit-frame-pointer"] if asan else []
    failures: list[str] = []
    audit_sources(failures)
    if failures:
        for m in failures:
            fail(m)
        print(f"test_item327_objc_integration: {len(failures)} audit violation(s)", file=sys.stderr)
        return 1
    vk = vulkan_headers_dir()
    if vk is None:
        print("test_item327_objc_integration: SKIP (Vulkan headers not found; set VULKAN_HEADERS)")
        return 0
    build_root = ROOT / "build"
    build_root.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item327-objc-", dir=str(build_root)))
    try:
        cc = os.environ.get("CC", "clang")
        env = clean_env()
        objdir = tmp / "plugin_obj"
        objdir.mkdir()
        print("  building production NVMTLDevice.m umbrella objects (build.sh)...")
        objs, bundle = build_plugin_objects(objdir, vk, cc)
        if asan:
            for unit in ("nvmtl_air_render_capture", "nvmtl_native_cmdsched",
                         "nvmtl_native_device", "nvmtl_native_render_g1_exec",
                         "nvmtl_native_render_g1_plan", "nvmtl_native_phx_transport"):
                proc = run([cc, "-std=c11", "-arch", "x86_64", "-O1", *sanitizer,
                            "-Isrc/nmplugin", "-c", SRC / f"{unit}.c",
                            "-o", objdir / f"{unit}.o"])
                if proc.returncode:
                    fail(f"ASan build for {unit} failed: {proc.stdout}")
                    return 1

        loader_obj = tmp / "nvmtl_air_nir_loader_instrumented.o"
        proc = run([cc, "-std=c11", "-arch", "x86_64", "-Wall", "-Wextra", "-Werror", "-O1", *sanitizer,
                    "-Isrc/nmplugin", "-include", str(FORBIDDEN_H),
                    "-DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL", "-DNVMTL_NATIVE_ISA_CACHE_EXTERNAL",
                    "-DNVMTL_AIR_NIR_GFX_LAYOUT_EXTERNAL", "-DNVMTL_AIR_NIR_FC_ENCODE_EXTERNAL",
                    "-c", "src/nmplugin/nvmtl_air_nir_loader.c", "-o", str(loader_obj)])
        if proc.returncode != 0:
            fail(f"instrumented native loader build failed:\n{proc.stdout}")
            return 1

        dev_obj = tmp / "NVMTLDevice_instrumented.o"
        dev_source = tmp / "strict_device_mock.m"
        dev_source.write_text(chr(10).join(('#include "NVMTLDevice.m"',
            '#include "test_wp_d_strict_windowserver_harness.m"', '')))
        proc = run([cc, "-arch", "x86_64", "-fobjc-arc", "-O1", *sanitizer, "-Wno-protocol",
                    "-Wno-incomplete-implementation", "-Wno-deprecated-declarations",
                    "-include", str(FORBIDDEN_H), "-Itests", "-Isrc/nmplugin",
                    "-DNVMTL_NATIVE_STANDALONE=1", "-DITEM327_WP_D_INTEGRATION=1",
                    "-c", dev_source, "-o", str(dev_obj)])
        if proc.returncode != 0:
            fail(f"instrumented production NVMTLDevice.m build failed:\n{proc.stdout}")
            return 1
        audit_production_object(dev_obj, "production NVMTLDevice.m object", failures,
                                require_spawn=False)
        audit_production_object(loader_obj, "instrumented native loader object", failures,
                                require_spawn=False)

        test_obj = tmp / "test_item327_objc_strict_render.o"
        proc = run([cc, "-arch", "x86_64", "-fobjc-arc", "-O1", *sanitizer, "-Wno-protocol",
                    "-Wno-incomplete-implementation", "-Wno-deprecated-declarations",
                    "-Wno-unused-function", f"-I{vk}", "-Isrc/nmplugin", "-Itests",
                    "-c", str(TEST_M), "-o", str(test_obj)])
        if proc.returncode != 0:
            fail(f"ObjC render integration test object build failed:\n{proc.stdout}")
            return 1

        binary = tmp / "test_item327_objc_strict_render"
        long_cmd = [cc, "-arch", "x86_64", *sanitizer, str(test_obj), str(dev_obj), str(loader_obj)]
        long_cmd += [str(o) for o in objs]
        long_cmd += ["-framework", "CoreFoundation", "-framework", "Foundation",
                     "-framework", "IOKit", "-framework", "IOSurface", "-framework", "Metal",
                     "-lc++", "-o", str(binary)]
        proc = run(long_cmd)
        if proc.returncode != 0:
            fail(f"ObjC render integration link failed:\n{proc.stdout}")
            return 1
        audit_deps(binary, "Item 327 ObjC production integration binary", failures)

        modes: list[tuple[str, pathlib.Path]] = []
        try:
            real_list = build_real_frontends(tmp, env)
        except RuntimeError as exc:
            fail(str(exc))
            return 1
        modes.extend(real_list)
        try:
            dd, dm = build_frontend_double(tmp, cc)
            modes.append((dm, dd))
        except RuntimeError as exc:
            fail(str(exc))
            return 1
        if not modes:
            fail("no frontend mode available")
            return 1

        # Zero-dependency audit across production bundle, test binary, compiler
        # components and the labelled test double (reported per tier).
        artifacts: list[tuple[str, pathlib.Path]] = [
            ("production-bundle", bundle),
            ("test-binary", binary),
        ]
        for mode, dylib in modes:
            artifacts.append(("compiler-dylib" if mode.startswith("real") else "test-tool", dylib))
        zdata = audit_zero_deps(artifacts, failures, "Item 327 production/compiler/test tools")
        if zdata:
            for path_str, entry in zdata.get("artifacts", {}).items():
                if str(bundle) == path_str and not entry.get("shared_bundle_legacy_anchors_present"):
                    failures.append("production bundle legacy anchors not reported by zero-deps audit")

        evidence_by_real: dict[str, list[str]] = {}
        for mode, dylib in modes:
            run_root = tmp / f"run-{mode}"
            run_root.mkdir()
            benv = clean_env({
                "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
                "HOME": str(tmp),
                "TMPDIR": str(tmp),
                "NVMTL_LOG_PATH": str(run_root / "nvmtl.log"),
            })
            if asan:
                benv["ASAN_OPTIONS"] = "detect_leaks=0"
            proc = run([str(binary), str(run_root), str(dylib),
                        "real" if mode.startswith("real") else "double"], env=benv)
            if proc.returncode != 0:
                fail(f"ObjC render integration failed (mode={mode}):\n{proc.stdout}")
                return 1
            if "test_item327_objc_strict_render: PASS" not in proc.stdout:
                fail(f"ObjC render integration missing PASS line (mode={mode}):\n{proc.stdout}")
                return 1
            render_ev = [ln for ln in proc.stdout.splitlines()
                         if ln.startswith("EVIDENCE_OBJC_RENDER ")]
            deps_ev = [ln for ln in proc.stdout.splitlines()
                       if ln.startswith("EVIDENCE_OBJC_DEPS ")]
            if not render_ev:
                fail(f"ObjC render integration produced no EVIDENCE_OBJC_RENDER line (mode={mode}):\n{proc.stdout}")
                return 1
            if len(deps_ev) != 1:
                fail(f"ObjC render integration produced no unique EVIDENCE_OBJC_DEPS line (mode={mode}):\n{proc.stdout}")
                return 1
            for tok in ("spawn=0", "dlopen_bad=0", "dlsym_bad=0", "forbidden_images=0",
                        "nir_images=1", "vkcreateinstance_absent=1"):
                if tok not in deps_ev[0]:
                    failures.append(f"mode={mode} dependency evidence missing {tok!r}: {deps_ev[0]}")
            for ln in render_ev + deps_ev:
                print("  " + ln)
            if mode.startswith("real"):
                evidence_by_real[mode] = render_ev
                core_display = pathlib.Path("/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib")
                if core_display.is_file() and not any(
                    "coredisplay=4/4 gpupass_wave=32" in ln and "nvsc_cold_warm_equal=1 gpupass_capture=1" in ln
                    and "gpupass_available8_capture=1" in ln
                    for ln in render_ev
                ):
                    failures.append(f"mode={mode} missing real CoreDisplay strict admission and capture evidence")
                if not any("native_submit table_draws=5 direct_draws=1 live_mock_bos=0" in line
                           for line in render_ev) or "test_wp_d_strict_windowserver_harness: PASS" not in proc.stdout:
                    failures.append(f"mode={mode} missing native render or WP-D lifecycle evidence")
            log_text = ""
            logp = run_root / "nvmtl.log"
            if logp.is_file():
                log_text = logp.read_text(encoding="utf-8", errors="replace")
            for bad in ("dlopen(libnvmtl_translate", "libLLVM", "air-opt:",
                        "dlopen(/Library/GPUBundles/nvmtl/libvulkan",
                        "metal2vulkan"):
                if bad in log_text and "refused" not in bad and "disabled in strict AIR" not in bad:
                    failures.append(f"mode={mode} production log shows forbidden token {bad!r}")
            for need in (r"strict AIR decode item327_vs_interp vertex",
                         r"strict AIR decode item327_ps_interp fragment",
                         r"strict AIR decode item327_ps_legacy fragment"):
                if not re.search(need, log_text):
                    failures.append(f"mode={mode} production log missing strict gateway decode line {need!r}")
            if "strict AIR render encoder refused:" not in log_text:
                failures.append(f"mode={mode} production log missing strict render encoder refusal line")
        if len(evidence_by_real) > 1:
            keys = list(evidence_by_real)
            base = evidence_by_real[keys[0]]
            for k in keys[1:]:
                if evidence_by_real[k] != base:
                    failures.append(f"Mesa release/debug ObjC render evidence mismatch: {keys[0]} vs {k}")
        if failures:
            for m in failures:
                fail(m)
            return 1
        print(f"test_item327_objc_integration: OK (production Objective-C library load/interpolated-color "
              f"VS+PS function/interface-mismatch PSO refusal/render PSO/strict texture/vertex buffer/"
              f"render pass encoder/bindings/draw/endEncoding/commit refused+callbacks executed CPU-only; "
              f"modes={','.join(m for m, _ in modes)}; strict barycentric CPU reference/callbacks/lifetime/order/"
              f"dependency isolation verified; CPU reference only, cannot prove GPU pixels; no "
              f"LLVM/air-opt/translator/metal2vulkan/Vulkan/Turnip/RADV fallback or GPU submission)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
